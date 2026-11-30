/**
 * resolve.ts — resolution POLICY over the config data.
 *
 * Everything that answers "given this config, what actually applies?":
 *   - axesForHead / resolvedAxesDefault — the 4 live axes, Z/A per head
 *   - headsAccepting — which sockets a tool's fixture fits
 *   - resolveTargets — the tool→machine feed override chain
 *   - toolForLayer  — SVG layer name → tool
 *   - requiredAxes / canRunTool — bake-time feasibility
 *
 * Stages import these rather than restating a rule inline.
 */

import type {
    AxisConfig,
    MachineConfig,
    OpTarget,
    ToolProfile,
    ToolType,
} from "./schema.js";
import { TOOL_PROFILES } from "./tools.js";

/**
 * Resolved axes: the 4 AxisConfig (x, y, z, a) + fCpu as a flat slice.
 * X/Y are the shared gantry; Z and A belong to ONE head, named by whoever
 * resolved them. Used by wire/choreograph/discretize, which need the 4 axes
 * but must not re-resolve the head on every call.
 */
export interface ResolvedAxes {
    readonly x: AxisConfig;
    readonly y: AxisConfig;
    readonly z: AxisConfig;
    readonly a: AxisConfig;
    readonly fCpu: number;
}

/**
 * The 4 axes with Z/A taken from `head`. The shared primitive: anything that
 * converts mm to steps on a Z or an A must go through here, naming the head it
 * means, because stepsPerUnit/maxFeed/maxAccel are all per-head and a
 * trajectory is shaped by all four.
 *
 * Throws on a head the machine does not have rather than clamping: a wrong
 * head's calibration would cut wrong with no error.
 */
export function axesForHead(machine: MachineConfig, head: number): ResolvedAxes {
    const h = machine.heads[head];
    if (!h) throw new RangeError(`no head ${head} (machine has ${machine.heads.length})`);
    return { x: machine.x, y: machine.y, z: h.z, a: h.a, fCpu: machine.fCpu };
}

/**
 * The 4 axes resolved against `defaultHead`.
 *
 * On a dual-head machine this is one head's calibration whatever the work's
 * head: for head-indifferent uses (fCpu, X/Y) and the initial binding only.
 * Per-block code wants `axesForHead`.
 */
export function resolvedAxesDefault(machine: MachineConfig): ResolvedAxes {
    return axesForHead(machine, machine.defaultHead);
}

/**
 * Head indices whose fixture accepts `tool` and whose Z and A nodes the tool
 * needs are required, in machine order. A head off the bus takes nothing.
 *
 * Empty means no head can hold it — a config-level impossibility worth naming
 * at the boundary, not a scheduling failure to work around.
 */
export function headsAccepting(machine: MachineConfig, tool: ToolType): number[] {
    const profile = Object.values(TOOL_PROFILES).find((p) => p.toolType === tool);
    const req = profile ? requiredAxes(profile) : { z: true, a: false };
    const out: number[] = [];
    machine.heads.forEach((h, i) => {
        if (!h.accepts.includes(tool)) return;
        if ((req.z && !h.z.node.required) || (req.a && !h.a.node.required)) return;
        out.push(i);
    });
    return out;
}

/**
 * The four operation targets, with the tool→machine override chain already
 * applied: the one place that chain is spelled out, so stages never write
 * their own `??` fallback.
 *
 * `machine.*` is always populated (filled at load from DEFAULTS), so every
 * field here is defined except where the model itself says "unset":
 *   - accel is optional throughout — unset means "derive from axis ceilings",
 *     which is not the same as any particular number.
 *   - slew feed/accel unset means "use the A axis ceiling".
 *
 * Targets are still subject to per-axis clamping downstream; this resolves
 * WHAT was asked for, not what is physically permitted.
 */
export interface ResolvedTargets {
    /** Cut feed, mm/s. Tool overrides machine. */
    readonly cutFeed: number;
    /** Plunge feed, mm/s. Tool overrides machine. */
    readonly plungeFeed: number;
    /** Travel feed, mm/s. Machine-owned — no tool override. */
    readonly travelFeed: number;
    /** Standalone-A slew. Machine-owned — no tool override. */
    readonly slew: OpTarget;
}

/** Resolve all operation targets for a tool on a machine. See ResolvedTargets. */
export function resolveTargets(
    machine: MachineConfig,
    profile: ToolProfile,
): ResolvedTargets {
    return {
        cutFeed: profile.cutFeed ?? machine.feed.cutFallback,
        plungeFeed: profile.plungeFeed ?? machine.feed.plungeFallback,
        travelFeed: machine.feed.travelDefault,
        slew: machine.slew,
    };
}

/**
 * Resolve an SVG layer name to the tool that cuts it. Case-insensitive match
 * against the profile registry's keys (a layer named "Knife" picks KNIFE).
 * Returns undefined for an unrecognised name — the caller decides whether to
 * fall back to a default tool or reject the layer.
 *
 * `name` is a single layer label, NOT a '/'-separated key: revolver slot
 * parsing (splitting "revolver_pen/slot3" into parent + slot) is the block
 * assembler's job. This only maps one label to one profile.
 */
export function toolForLayer(
    name: string,
    profiles: Readonly<Record<string, ToolProfile>> = TOOL_PROFILES,
): ToolProfile | undefined {
    const key = name.trim().toLowerCase();
    return profiles[key];
}

/**
 * Which axes a tool's motion actually drives, beyond the always-present X/Y:
 *   - Z, always: every tool is lowered to its cut height and lifted clear.
 *   - A when the tool steers it: tangential tools track the path tangent;
 *     the revolver selects slots by A rotation (chamberOffsets present).
 *
 * Keyed on behaviour, not tool identity, so "required iff actually used".
 */
export function requiredAxes(profile: ToolProfile): { readonly z: boolean; readonly a: boolean } {
    return {
        z: true,
        a: profile.tangential || profile.chamberOffsets !== undefined,
    };
}

/**
 * (ok, reason) — is `profile` PHYSICALLY runnable on this machine's bus? The
 * bake-time feasibility gate. NOT a mount check (which tool is screwed in is
 * runtime state); this asks whether the nodes the tool needs are wired up
 * (`required`) on the bus:
 *   - X and Y axis nodes (always),
 *   - a Z node on some head,
 *   - an A node on some head (if the tool steers A),
 *   - a required peripheral for each requiredPeripheralTypes entry.
 *
 * `required` means attached/wired, not alive — no ping is issued. reason lists
 * the missing nodes when ok is false.
 */
export function canRunTool(
    machine: MachineConfig,
    profile: ToolProfile,
): readonly [boolean, string] {
    const missing: string[] = [];

    if (!machine.x.node.required) missing.push("X axis node");
    if (!machine.y.node.required) missing.push("Y axis node");

    const req = requiredAxes(profile);
    if (req.z && !machine.heads.some((h) => h.z.node.required)) missing.push("Z axis node");
    if (req.a && !machine.heads.some((h) => h.a.node.required)) missing.push("A axis node");

    for (const type of profile.requiredPeripheralTypes) {
        if (!machine.peripherals.some((p) => p.required && p.type === type)) {
            missing.push(`peripheral type 0x${type.toString(16).padStart(2, "0")}`);
        }
    }

    if (missing.length > 0) {
        return [false, `${profile.name}: bus is missing ${missing.join(", ")}`];
    }
    return [true, ""];
}
