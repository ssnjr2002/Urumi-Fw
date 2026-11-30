/**
 * validate.test.ts — one describe() per rule in validate.ts.
 *
 * Rules are independent functions over a whole ControllerConfig, so each is
 * tested against a minimal hand-built config rather than a fixture machine.
 * Adding a rule should mean adding a describe() here and nothing else.
 *
 * The final describe covers loadConfig — the parse ⨟ validate composition,
 * where the two passes' contracts meet.
 */

import { describe, it, expect } from "vitest";
import {
    axisConfig,
    busNode,
    machineConfig,
    NodeType,
    qualityConfig,
    toolHead,
    toolProfile,
    type MachineConfig,
    type ToolProfile,
    type ControllerConfig,
    ToolType,
} from "../../../src/config/schema.js";
import { KNIFE } from "../../../src/config/tools.js";
import { validateConfig } from "../../../src/config/validate.js";
import { headsAccepting } from "../../../src/config/resolve.js";
import { loadConfig, parseConfig } from "../../../src/config/load.js";

/** A sane baseline: capped X/Y, distinct node ids, one head. */
function cfg(machine?: Partial<Parameters<typeof machineConfig>[3]>): ControllerConfig {
    const m = machineConfig(
        axisConfig(busNode(1), 160, { maxFeed: 80, maxAccel: 1000 }),
        axisConfig(busNode(2), 160, { maxFeed: 80, maxAccel: 1000 }),
        [
            toolHead(
                axisConfig(busNode(3), 300, { maxFeed: 10 }),
                axisConfig(busNode(4), 45, { maxFeed: 100, maxAccel: 500, rotary: true }),
                { accepts: [ToolType.KNIFE] },
            ),
        ],
        machine as Partial<MachineConfig>,
    );
    return { machine: m, quality: qualityConfig(), toolProfiles: {} };
}

const errors = (c: ControllerConfig) => validateConfig(c).errors;
const warnings = (c: ControllerConfig) => validateConfig(c).warnings;

describe("baseline", () => {
    it("a sane config produces no errors and no warnings", () => {
        expect(validateConfig(cfg())).toEqual({ errors: [], warnings: [] });
    });
});

describe("rule: powerCoherent", () => {
    const knife = (power: object, machine?: Partial<MachineConfig>): ControllerConfig => {
        const c = cfg(machine);
        return { ...c, toolProfiles: { knife: toolProfile("knife", { ...KNIFE, id: 1, power: power as ToolProfile["power"] }) } };
    };
    const periph = { peripherals: [busNode(8, { type: NodeType.KNIFE_OSC })] };

    it("accepts a knife oscillator", () => {
        expect(errors(knife({ node: { id: 8, type: 3 }, settleS: 0.3 }, periph))).toEqual([]);
    });

    it("accepts the laser's node (a bench stand-in)", () => {
        expect(errors(knife({ node: { id: 3, type: 1 }, settleS: 0 }, { laser: { node: 3 } } as Partial<MachineConfig>))).toEqual([]);
    });

    it("accepts a knife oscillator that is not required", () => {
        const loose = { peripherals: [busNode(8, { type: NodeType.KNIFE_OSC, required: false })] };
        expect(errors(knife({ node: { id: 8, type: 3 }, settleS: 0 }, loose))).toEqual([]);
    });

    it("errors on a node that is absent or not a knife oscillator", () => {
        const msg = "tools.knife.power.node: {id: 8, type: 3} is not a KNIFE_OSC " +
            "peripheral or the laser's STEPPER node";
        expect(errors(knife({ node: { id: 8, type: 3 }, settleS: 0 }))).toContain(msg);
        expect(errors(knife({ node: { id: 3, type: 3 }, settleS: 0 }, { laser: { node: 3 } } as Partial<MachineConfig>)))
            .not.toEqual([]);
    });

    it("errors on a negative settle and an incoherent duty block", () => {
        const e = errors(knife({ node: { id: 8, type: 3 }, settleS: -1, dutyLimits: { maxOnS: 20, minOnS: 20, dwellS: 0 } }, periph));
        expect(e).toContain("tools.knife.power.settleS: must be >= 0 (got -1)");
        expect(e).toContain("tools.knife.power.dutyLimits.dwellS: must be > 0 (got 0)");
        expect(e).toContain("tools.knife.power.dutyLimits: minOnS (20) must be < maxOnS (20)");
    });
});

describe("rule: nonNegativeCeilings", () => {
    it("errors on a negative axis ceiling", () => {
        const c = cfg();
        const bad: ControllerConfig = {
            ...c,
            machine: { ...c.machine, x: { ...c.machine.x, maxAccel: -1 } },
        };
        expect(errors(bad)).toContain("machine.x.maxAccel: must be >= 0 (got -1)");
    });

    it("errors on more precision than the controller keeps", () => {
        const c = cfg();
        const bad: ControllerConfig = {
            ...c,
            machine: { ...c.machine, x: { ...c.machine.x, stepsPerUnit: 1 / 3 } },
        };
        expect(errors(bad).join("\n")).toMatch(/machine\.x\.stepsPerUnit: .* more precision/);
    });

    it("0 is legal (uncapped), not an error", () => {
        const c = cfg();
        const zero: ControllerConfig = {
            ...c,
            machine: { ...c.machine, x: { ...c.machine.x, maxAccel: 0 } },
        };
        expect(errors(zero)).toEqual([]);
    });
});

describe("rule: nonNegativeTargets", () => {
    it("errors on a negative slew feed", () => {
        expect(errors(cfg({ slew: { feed: -5 } }))).toContain("machine.slew.feed: must be >= 0");
    });

    it("errors on a machine feed below 1", () => {
        expect(errors(cfg({ feed: { cutFallback: 0.5, travelDefault: 80, plungeFallback: 20, liftFeed: 20 } })))
            .toContain("machine.feed.cutFallback: must be >= 1 (got 0.5)");
    });

    it("errors on a negative tool target feed", () => {
        const c = cfg();
        const bad: ControllerConfig = {
            ...c,
            toolProfiles: { knife: toolProfile("knife", { cutFeed: -1 }) },
        };
        expect(errors(bad)).toContain("tools.knife.cutFeed: must be >= 0 (got -1)");
    });
});

describe("rule: xyMustBeCapped", () => {
    it("warns when X/Y feed is uncapped", () => {
        const c = cfg();
        const un: ControllerConfig = {
            ...c,
            machine: { ...c.machine, y: { ...c.machine.y, maxFeed: 0 } },
        };
        expect(warnings(un).some((w) => w.startsWith("machine.y.maxFeed"))).toBe(true);
    });

    it("does not warn about an uncapped Z or A (legitimately common)", () => {
        expect(warnings(cfg())).toEqual([]);
    });
});

describe("rule: targetsUnderCeilings", () => {
    it("warns when a tool cut feed exceeds the XY ceiling", () => {
        const c = cfg();
        const over: ControllerConfig = {
            ...c,
            toolProfiles: { knife: toolProfile("knife", { cutFeed: 500 }) },
        };
        expect(warnings(over)).toContain(
            "tools.knife.cutFeed 500 exceeds axis ceiling 80 (clamped)",
        );
    });

    it("uses the INHERITED value when the tool does not override", () => {
        // plungeFallback 20 > Z maxFeed 10 — the exact latent bug the value
        // model surfaced in the bench config.
        const c = cfg({ feed: { cutFallback: 80, travelDefault: 80, plungeFallback: 20, liftFeed: 20 } });
        const withTool: ControllerConfig = { ...c, toolProfiles: { knife: toolProfile("knife") } };
        expect(warnings(withTool)).toContain(
            "tools.knife.plungeFeed 20 exceeds axis ceiling 10 (clamped)",
        );
    });

    it("an uncapped (0) ceiling never triggers the warning", () => {
        const c = cfg();
        const uncapped: ControllerConfig = {
            ...c,
            machine: {
                ...c.machine,
                x: { ...c.machine.x, maxFeed: 0 },
                y: { ...c.machine.y, maxFeed: 0 },
            },
            toolProfiles: { knife: toolProfile("knife", { cutFeed: 9999 }) },
        };
        expect(uncapped && warnings(uncapped).some((w) => w.includes("cutFeed"))).toBe(false);
    });
});

describe("rule: uniqueNodeIds", () => {
    it("errors when two axes share a node id", () => {
        const dup = machineConfig(
            axisConfig(busNode(1), 160, { maxFeed: 80, maxAccel: 1000 }),
            axisConfig(busNode(1), 160, { maxFeed: 80, maxAccel: 1000 }), // ← same id
            [toolHead(axisConfig(busNode(3), 300), axisConfig(busNode(4), 45))],
        );
        const e = errors({ machine: dup, quality: qualityConfig(), toolProfiles: {} });
        expect(e.some((m) => m.includes("node id 1") && m.includes("machine.x, machine.y"))).toBe(
            true,
        );
    });

    it("errors when a peripheral collides with an axis", () => {
        const c = cfg({ peripherals: [busNode(3, { type: 0x02 })] });
        expect(errors(c).some((m) => m.includes("node id 3"))).toBe(true);
    });

    it("names every claimant so the operator knows what to edit", () => {
        const c = cfg({ peripherals: [busNode(4, { type: 0x02 })] });
        expect(errors(c)[0]).toContain("machine.heads[0].a, machine.peripherals[0]");
    });
});

describe("rule: headCountSupported", () => {
    it("errors past the controller's head count", () => {
        const c = cfg();
        const h = c.machine.heads[0]!;
        const three = { ...c, machine: { ...c.machine, heads: [h, h, h] } };
        expect(errors(three)).toContain("machine.heads: 3 head(s); the controller supports 1 to 2");
    });

    it("accepts one head", () => {
        expect(errors(cfg()).some((m) => m.startsWith("machine.heads:"))).toBe(false);
    });
});

describe("rule: defaultHeadInRange", () => {
    it("errors when defaultHead exceeds the head count", () => {
        expect(errors(cfg({ defaultHead: 2 }))).toContain(
            "machine.defaultHead: 2 is out of range (machine has 1 head(s))",
        );
    });

    it("errors on a negative defaultHead", () => {
        expect(errors(cfg({ defaultHead: -1 })).length).toBe(1);
    });

    it("accepts the last valid index", () => {
        expect(errors(cfg({ defaultHead: 0 }))).toEqual([]);
    });
});

describe("rule: headsHaveAxesForAccepted", () => {
    it("warns, and the head takes no such tool, when its A node is absent", () => {
        const m = machineConfig(
            axisConfig(busNode(1), 160, { maxFeed: 80, maxAccel: 1000 }),
            axisConfig(busNode(2), 160, { maxFeed: 80, maxAccel: 1000 }),
            [
                toolHead(
                    axisConfig(busNode(3), 300),
                    axisConfig(busNode(4, { required: false }), 45),
                    { accepts: [ToolType.KNIFE] },
                ),
            ],
        );
        const c = { machine: m, quality: qualityConfig(), toolProfiles: {} };
        expect(errors(c).some((x) => x.includes("steers A"))).toBe(false);
        expect(warnings(c).some((x) => x.includes("steers A"))).toBe(true);
        expect(headsAccepting(m, ToolType.KNIFE)).toEqual([]);
    });

    it("says nothing when the head has the axes its accepted tools need", () => {
        expect(errors(cfg())).toEqual([]);
    });
});

// ── the two-pass composition ─────────────────────────────────────────────────

describe("loadConfig (parse ⨟ validate)", () => {
    const base = {
        machine: {
            meshOn: false,
            x: { node: { id: 1 }, stepsPerUnit: 160, maxFeed: 80, maxAccel: 1000 },
            y: { node: { id: 2 }, stepsPerUnit: 160, maxFeed: 80, maxAccel: 1000 },
            heads: [
                {
                    accepts: ["knife"],
                    z: { node: { id: 3 }, stepsPerUnit: 300, maxFeed: 10 },
                    a: { node: { id: 4 }, stepsPerUnit: 45, maxFeed: 100, maxAccel: 500 },
                },
            ],
        },
        tools: { knife: { id: 1, cutFeed: 40, plungeFeed: 10 } },
    };
    const json = (patch: object = {}) => JSON.stringify({ ...base, ...patch });

    it("accepts a config that is both well-formed and sane", () => {
        const r = loadConfig(json());
        expect(r.ok).toBe(true);
        // Only the listed knife exists, and it fits.
        if (r.ok) expect(r.warnings).toEqual([]);
    });

    it("rejects a semantic error that parseConfig alone accepts", () => {
        // Duplicate node ids: structurally perfect, physically broken. This is
        // the gap that existed while validate was a pass nobody called.
        const dup = json({
            machine: {
                ...base.machine,
                y: { ...base.machine.y, node: { id: 1 } },
            },
        });
        expect(parseConfig(dup).ok).toBe(true);
        const r = loadConfig(dup);
        expect(r.ok).toBe(false);
        if (!r.ok) expect(r.errors.some((e) => e.includes("node id 1"))).toBe(true);
    });

    it("surfaces warnings without blocking the load", () => {
        const r = loadConfig(
            json({ tools: { knife: { id: 1, cutFeed: 500 } } }),
        );
        expect(r.ok).toBe(true);
        if (r.ok) expect(r.warnings.some((w) => w.includes("exceeds axis ceiling"))).toBe(true);
    });

    it("propagates a structural error from the parse pass unchanged", () => {
        const r = loadConfig('{"machine": {}}');
        expect(r.ok).toBe(false);
        if (!r.ok) expect(r.errors.length).toBeGreaterThan(1);
    });
});
