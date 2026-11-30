/**
 * Tests for config.ts — fresh (no Python test_config.py to port).
 * Verifies defaultConfig calibration, uniformMachine builder, preset
 * values, registries, quality defaults, and controllerConfig overrides.
 */

import { describe, it, expect } from "vitest";
import {
    ToolType,
    NodeType,
    busNode,
    axisConfig,
    toolProfile,
    toolHead,
    machineConfig,
    qualityConfig,
} from "../../src/config/schema.js";
import { PEN, KNIFE, CREASE, REVOLVER_PEN, TOOL_PROFILES, TOOL_PROFILES_BY_TYPE } from "../../src/config/tools.js";
import {
    uniformMachine,
    defaultConfig,
    controllerConfig,
} from "../machines.js";
import { toolLayer } from "../../src/toolpath/svg.js";

describe("config: BusNode", () => {
    it("defaults type=STEPPER, required=true", () => {
        const n = busNode(1);
        expect(n.id).toBe(1);
        expect(n.type).toBe(NodeType.STEPPER);
        expect(n.required).toBe(true);
    });

    it("accepts overrides", () => {
        const n = busNode(5, { type: NodeType.VACUUM, required: false });
        expect(n.id).toBe(5);
        expect(n.type).toBe(NodeType.VACUUM);
        expect(n.required).toBe(false);
    });
});

describe("config: AxisConfig", () => {
    it("defaults maxFeed=0, maxAccel=0, rotary=false", () => {
        const a = axisConfig(busNode(1), 160.0);
        expect(a.stepsPerUnit).toBe(160.0);
        expect(a.maxFeed).toBe(0);
        expect(a.maxAccel).toBe(0);
        expect(a.rotary).toBe(false);
    });

    it("accepts overrides", () => {
        const a = axisConfig(busNode(4), 51.667, { rotary: true, maxFeed: 100, maxAccel: 2000 });
        expect(a.rotary).toBe(true);
        expect(a.maxFeed).toBe(100);
        expect(a.maxAccel).toBe(2000);
    });
});

describe("config: ToolType", () => {
    it("has stable numeric values", () => {
        expect(ToolType.PEN).toBe(0x01);
        expect(ToolType.KNIFE).toBe(0x02);
        expect(ToolType.CREASE).toBe(0x03);
        expect(ToolType.REVOLVER_PEN).toBe(0x04);
    });
});

describe("config: ToolProfile presets", () => {
    it("PEN: non-tangential, type PEN", () => {
        expect(PEN.name).toBe("pen");
        expect(PEN.toolType).toBe(ToolType.PEN);
        expect(PEN.tangential).toBe(false);
        // Presets carry no cut feed; the machine fallback (80) supplies it.
        expect(PEN.cutFeed).toBeUndefined();
    });

    it("KNIFE: tangential, wired (unwind), type KNIFE", () => {
        expect(KNIFE.name).toBe("knife");
        expect(KNIFE.toolType).toBe(ToolType.KNIFE);
        expect(KNIFE.tangential).toBe(true);
        expect(KNIFE.unwind).toBe(true);
        expect(KNIFE.offsetMm).toBe(0);
        expect(KNIFE.cornerAngleDeg).toBe(20);
    });

    it("CREASE: tangential, free-spinning (no unwind), type CREASE", () => {
        expect(CREASE.name).toBe("crease");
        expect(CREASE.toolType).toBe(ToolType.CREASE);
        expect(CREASE.tangential).toBe(true);
        expect(CREASE.unwind).toBe(false);
        expect(CREASE.cornerAngleDeg).toBe(30);
    });

    it("all presets have empty requiredPeripheralTypes", () => {
        expect(PEN.requiredPeripheralTypes).toEqual([]);
        expect(KNIFE.requiredPeripheralTypes).toEqual([]);
        expect(CREASE.requiredPeripheralTypes).toEqual([]);
        expect(REVOLVER_PEN.requiredPeripheralTypes).toEqual([]);
    });

    it("PEN/KNIFE/CREASE have default toolOffset (0,0) and no chamberOffsets", () => {
        expect(PEN.toolOffset).toEqual({ xOffset: 0, yOffset: 0 });
        expect(KNIFE.toolOffset).toEqual({ xOffset: 0, yOffset: 0 });
        expect(CREASE.toolOffset).toEqual({ xOffset: 0, yOffset: 0 });
        expect(PEN.chamberOffsets).toBeUndefined();
        expect(KNIFE.chamberOffsets).toBeUndefined();
        expect(CREASE.chamberOffsets).toBeUndefined();
    });
});

describe("config: REVOLVER_PEN preset", () => {
    it("is non-tangential, type REVOLVER_PEN", () => {
        expect(REVOLVER_PEN.name).toBe("revolver_pen");
        expect(REVOLVER_PEN.toolType).toBe(ToolType.REVOLVER_PEN);
        expect(REVOLVER_PEN.tangential).toBe(false);
    });

    it("has 7 slot offsets at 360/7 degree intervals", () => {
        expect(REVOLVER_PEN.chamberOffsets).toHaveLength(7);
        expect(REVOLVER_PEN.chamberOffsets![0]).toBe(0);
        expect(REVOLVER_PEN.chamberOffsets![1]).toBeCloseTo(360 / 7, 5);
        expect(REVOLVER_PEN.chamberOffsets![6]).toBeCloseTo(6 * 360 / 7, 5);
    });

    it("has a toolOffset (placeholder 0,0 until measured)", () => {
        expect(REVOLVER_PEN.toolOffset).toEqual({ xOffset: 0, yOffset: 0 });
    });
});

describe("config: TOOL_PROFILES registries", () => {
    it("TOOL_PROFILES keyed by name with 4 entries", () => {
        expect(Object.keys(TOOL_PROFILES)).toHaveLength(4);
        expect(TOOL_PROFILES.pen).toBe(PEN);
        expect(TOOL_PROFILES.knife).toBe(KNIFE);
        expect(TOOL_PROFILES.crease).toBe(CREASE);
        expect(TOOL_PROFILES.revolver_pen).toBe(REVOLVER_PEN);
    });

    it("TOOL_PROFILES_BY_TYPE keyed by toolType", () => {
        expect(TOOL_PROFILES_BY_TYPE[ToolType.PEN]).toBe(PEN);
        expect(TOOL_PROFILES_BY_TYPE[ToolType.KNIFE]).toBe(KNIFE);
        expect(TOOL_PROFILES_BY_TYPE[ToolType.CREASE]).toBe(CREASE);
        expect(TOOL_PROFILES_BY_TYPE[ToolType.REVOLVER_PEN]).toBe(REVOLVER_PEN);
    });
});

// SVG layers are matched to these names (toolpath/svg.ts toolLayer), so each must
// survive an exporter's dedup suffix and a chamber split, and never be a name
// a drawing app gives its own groups.
describe("config: tool preset names", () => {
    const names = Object.keys(TOOL_PROFILES);

    it.each(names)("%s is lowercase, with no '.' or trailing _<digits>", (name) => {
        expect(name).toMatch(/^[a-z][a-z0-9_]*$/);
        expect(name).not.toMatch(/_\d+$/);
    });

    it.each(names)("%s is not an app's own group name", (name) => {
        expect(name).not.toMatch(/^(layer\d*|group\d*|g\d+|path\d+)$/);
    });

    it.each(names)("%s is found as a layer, deduped or chambered", (name) => {
        expect(toolLayer(name, names)).toEqual({ tool: name, chamber: 0 });
        expect(toolLayer(`${name}_2`, names)).toEqual({ tool: name, chamber: 0 });
        expect(toolLayer(`${name}.1`, names)).toEqual({ tool: name, chamber: 1 });
    });
});

describe("config: ToolHead", () => {
    // `accepts` defaults to empty for the same reason the old `profile` seed
    // defaulted to undefined: an unconfigured head must not silently claim a
    // capability. The failure mode is worse now that the scheduler reads this
    // — defaulting to "everything" would let an undeclared head be handed work.
    it("defaults to accepting nothing, xOffset=0, yOffset=0", () => {
        const z = axisConfig(busNode(3), 1200);
        const a = axisConfig(busNode(4), 51.667, { rotary: true });
        const h = toolHead(z, a);
        expect(h.z).toBe(z);
        expect(h.a).toBe(a);
        expect(h.accepts).toEqual([]);
        expect(h.xOffset).toBe(0);
        expect(h.yOffset).toBe(0);
    });

    it("accepts an accepts list and XY offset overrides", () => {
        const h = toolHead(
            axisConfig(busNode(3), 1200),
            axisConfig(busNode(4), 51.667, { rotary: true }),
            { accepts: [ToolType.KNIFE, ToolType.CREASE], xOffset: 50, yOffset: -10 },
        );
        expect(h.accepts).toEqual([ToolType.KNIFE, ToolType.CREASE]);
        expect(h.xOffset).toBe(50);
        expect(h.yOffset).toBe(-10);
    });

    it("keeps accepts ORDERED — position is preference, not just membership", () => {
        const mk = (accepts: ToolType[]) =>
            toolHead(axisConfig(busNode(3), 1200), axisConfig(busNode(4), 51.667), { accepts });
        expect(mk([ToolType.KNIFE, ToolType.CREASE]).accepts[0]).toBe(ToolType.KNIFE);
        expect(mk([ToolType.CREASE, ToolType.KNIFE]).accepts[0]).toBe(ToolType.CREASE);
    });
});

describe("config: MachineConfig laser", () => {
    it("defaults to no laser", () => {
        const m = machineConfig(
            axisConfig(busNode(1), 160),
            axisConfig(busNode(2), 160),
            [toolHead(axisConfig(busNode(3), 1200), axisConfig(busNode(4), 51.667, { rotary: true }))],
        );
        expect(m.laser).toBeUndefined();
    });

    it("accepts a laser pointer reference", () => {
        const m = machineConfig(
            axisConfig(busNode(1), 160),
            axisConfig(busNode(2), 160),
            [
                toolHead(
                    axisConfig(busNode(3), 1200),
                    axisConfig(busNode(4), 51.667, { rotary: true }),
                    { xOffset: -50 },
                ),
            ],
            { laser: { node: 1 } },
        );
        expect(m.laser).toEqual({ node: 1 });
        expect(m.heads[0]!.xOffset).toBe(-50);
    });
});

describe("config: MachineConfig", () => {
    it("defaults defaultHead=0, fCpu=150e6, path/rapid feed 80, z feed 20, slew {}, peripherals=[]", () => {
        const m = machineConfig(
            axisConfig(busNode(1), 160),
            axisConfig(busNode(2), 160),
            [toolHead(axisConfig(busNode(3), 1200), axisConfig(busNode(4), 51.667, { rotary: true }))],
        );
        expect(m.defaultHead).toBe(0);
        expect(m.fCpu).toBe(150_000_000);
        expect(m.feed).toEqual({ cutFallback: 80, travelDefault: 80, plungeFallback: 20, liftFeed: 20 });
        expect(m.slew).toEqual({});
        expect(m.peripherals).toEqual([]);
    });
});

describe("config: uniformMachine", () => {
    it("builds symmetric X/Y with equal stepsPerUnit", () => {
        const m = uniformMachine(160, 51.667);
        expect(m.x.stepsPerUnit).toBe(160);
        expect(m.y.stepsPerUnit).toBe(160);
        expect(m.x.node.id).toBe(1);
        expect(m.y.node.id).toBe(2);
    });

    it("head Z=node3, A=node4 rotary, default profile KNIFE", () => {
        const m = uniformMachine(160, 51.667);
        const head = m.heads[0]!;
        expect(head.z.node.id).toBe(3);
        expect(head.a.node.id).toBe(4);
        expect(head.a.rotary).toBe(true);
        expect(head.accepts).toContain(ToolType.KNIFE);
    });

    it("accepts maxFeed/maxAccel/accepts options", () => {
        const m = uniformMachine(160, 51.667, {
            maxFeed: 100, maxAccel: 2000, accepts: [ToolType.PEN],
        });
        expect(m.x.maxFeed).toBe(100);
        expect(m.x.maxAccel).toBe(2000);
        expect(m.heads[0]!.accepts).toEqual([ToolType.PEN]);
    });
});

describe("config: defaultConfig", () => {
    const cfg = defaultConfig();

    it("X: 160 steps/mm, node 1, maxFeed 80, maxAccel 1000", () => {
        expect(cfg.machine.x.stepsPerUnit).toBe(160);
        expect(cfg.machine.x.node.id).toBe(1);
        expect(cfg.machine.x.maxFeed).toBe(80);
        expect(cfg.machine.x.maxAccel).toBe(1000);
    });

    it("Y: 160 steps/mm, node 2, maxFeed 80, maxAccel 1000", () => {
        expect(cfg.machine.y.stepsPerUnit).toBe(160);
        expect(cfg.machine.y.node.id).toBe(2);
        expect(cfg.machine.y.maxFeed).toBe(80);
        expect(cfg.machine.y.maxAccel).toBe(1000);
    });

    it("Z: 1200 steps/mm, node 3, maxFeed 10", () => {
        const z = cfg.machine.heads[0]!.z;
        expect(z.stepsPerUnit).toBe(1200);
        expect(z.node.id).toBe(3);
        expect(z.maxFeed).toBe(10);
        expect(z.rotary).toBe(false);
    });

    it("A: 51.667 steps/deg, node 4, rotary, maxFeed 100, maxAccel 2000", () => {
        const a = cfg.machine.heads[0]!.a;
        expect(a.stepsPerUnit).toBeCloseTo(51.667, 3);
        expect(a.node.id).toBe(4);
        expect(a.rotary).toBe(true);
        expect(a.maxFeed).toBe(100);
        expect(a.maxAccel).toBe(2000);
    });

    it("single head accepting the knife, offset (0, 0)", () => {
        expect(cfg.machine.heads).toHaveLength(1);
        expect(cfg.machine.heads[0]!.accepts).toContain(ToolType.KNIFE);
        expect(cfg.machine.heads[0]!.xOffset).toBe(0);
        expect(cfg.machine.heads[0]!.yOffset).toBe(0);
    });

    it("machine defaults: defaultHead 0, fCpu 150e6, cut and travel feed 80, plunge 20, no laser", () => {
        expect(cfg.machine.defaultHead).toBe(0);
        expect(cfg.machine.fCpu).toBe(150_000_000);
        expect(cfg.machine.feed).toEqual({ cutFallback: 80, travelDefault: 80, plungeFallback: 20, liftFeed: 20 });
        expect(cfg.machine.laser).toBeUndefined();
    });

    it("toolProfiles has 4 entries (pen, knife, crease, revolver_pen), ids 1..4", () => {
        expect(cfg.toolProfiles.pen).toEqual({ ...PEN, id: 1 });
        expect(cfg.toolProfiles.knife).toEqual({ ...KNIFE, id: 2 });
        expect(cfg.toolProfiles.crease).toEqual({ ...CREASE, id: 3 });
        expect(cfg.toolProfiles.revolver_pen).toEqual({ ...REVOLVER_PEN, id: 4 });
    });
});

describe("config: QualityConfig", () => {
    it("defaults match the parity spec", () => {
        const q = qualityConfig();
        expect(q.chordTol).toBe(0.01);
        expect(q.dvMax).toBe(3.0);
        expect(q.vMin).toBe(0.5);
        expect(q.dtMax).toBe(0.05);
        expect(q.dtMin).toBe(1e-6);
        expect(q.angleTol).toBe(5.0);
        expect(q.gapTol).toBe(0.01);
        expect(q.nKappa).toBe(20);
        expect(q.junctionDeviation).toBe(0.05);
        expect(q.dsMax).toBe(0.5);
        expect(q.dthetaMax).toBe(2.0);
    });

    it("accepts overrides", () => {
        const q = qualityConfig({ chordTol: 0.005, dsMax: 0.3 });
        expect(q.chordTol).toBe(0.005);
        expect(q.dsMax).toBe(0.3);
        expect(q.dvMax).toBe(3.0);
    });
});

describe("config: controllerConfig overrides", () => {
    it("patches machine with a custom one", () => {
        const custom = uniformMachine(200, 100);
        const cfg = controllerConfig({ machine: custom });
        expect(cfg.machine.x.stepsPerUnit).toBe(200);
        expect(cfg.machine.y.stepsPerUnit).toBe(200);
    });

    it("patches quality", () => {
        const cfg = controllerConfig({ quality: qualityConfig({ vMin: 1.0 }) });
        expect(cfg.quality.vMin).toBe(1.0);
    });

    it("patches toolProfiles", () => {
        const fastPen = toolProfile("pen", { cutFeed: 120 });
        const cfg = controllerConfig({ toolProfiles: { pen: fastPen } });
        expect(cfg.toolProfiles.pen?.cutFeed).toBe(120);
    });
});

