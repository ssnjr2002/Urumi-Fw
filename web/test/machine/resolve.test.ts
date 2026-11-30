/**
 * Tests for config helpers — layer→tool resolution and the bake-time
 * node-presence feasibility gate.
 */

import { describe, it, expect } from "vitest";
import { toolForLayer, canRunTool, requiredAxes } from "../../src/config/resolve.js";
import {
    axisConfig,
    busNode,
    toolHead,
    toolProfile,
    machineConfig,
    ToolType,
    NodeType,
    type MachineConfig,
} from "../../src/config/schema.js";
import { PEN, KNIFE, CREASE, REVOLVER_PEN } from "../../src/config/tools.js";

// A machine with every axis node wired; per-test we knock out nodes.
function machine(opts?: {
    xPresent?: boolean;
    yPresent?: boolean;
    zPresent?: boolean;
    aPresent?: boolean;
    peripherals?: { type: NodeType; required: boolean }[];
}): MachineConfig {
    const {
        xPresent = true,
        yPresent = true,
        zPresent = true,
        aPresent = true,
        peripherals = [],
    } = opts ?? {};
    const head = toolHead(
        axisConfig(busNode(3, { required: zPresent }), 1200),
        axisConfig(busNode(4, { required: aPresent }), 51.667, { rotary: true }),
    );
    return machineConfig(
        axisConfig(busNode(1, { required: xPresent }), 160),
        axisConfig(busNode(2, { required: yPresent }), 160),
        [head],
        {
            peripherals: peripherals.map((p, i) =>
                busNode(10 + i, { type: p.type, required: p.required }),
            ),
        },
    );
}

describe("toolForLayer", () => {
    it("maps a case-insensitive name to its profile", () => {
        expect(toolForLayer("knife")).toBe(KNIFE);
        expect(toolForLayer("Knife")).toBe(KNIFE);
        expect(toolForLayer("  PEN ")).toBe(PEN);
    });

    it("returns undefined for an unknown name", () => {
        expect(toolForLayer("laser")).toBeUndefined();
    });
});

describe("requiredAxes", () => {
    it("pen needs Z but not A", () => {
        expect(requiredAxes(PEN)).toEqual({ z: true, a: false });
    });

    it("tangential tools need A", () => {
        expect(requiredAxes(KNIFE).a).toBe(true);
        expect(requiredAxes(CREASE).a).toBe(true);
    });

    it("revolver needs A (slot selection) though not tangential", () => {
        expect(REVOLVER_PEN.tangential).toBe(false);
        expect(requiredAxes(REVOLVER_PEN).a).toBe(true);
    });

    it("Z is required by every tool", () => {
        expect(requiredAxes(PEN).z).toBe(true);
        expect(requiredAxes(KNIFE).z).toBe(true);
    });
});

describe("canRunTool (node presence, not mount)", () => {
    it("pen runs on a bus with only X/Y/Z required", () => {
        const [ok, reason] = canRunTool(machine({ aPresent: false }), PEN);
        expect(ok).toBe(true);
        expect(reason).toBe("");
    });

    it("does NOT depend on what tool is mounted on the head", () => {
        // head seeds PEN, but a KNIFE runs because the A node is wired
        const [ok] = canRunTool(machine(), KNIFE);
        expect(ok).toBe(true);
    });

    it("knife fails when no head has an A node wired", () => {
        const [ok, reason] = canRunTool(machine({ aPresent: false }), KNIFE);
        expect(ok).toBe(false);
        expect(reason).toContain("A axis node");
    });

    it("fails when X node is not required", () => {
        const [ok, reason] = canRunTool(machine({ xPresent: false }), PEN);
        expect(ok).toBe(false);
        expect(reason).toContain("X axis node");
    });

    it("fails when no Z node is wired", () => {
        const [ok, reason] = canRunTool(machine({ zPresent: false }), PEN);
        expect(ok).toBe(false);
        expect(reason).toContain("Z axis node");
    });

    it("requires a required peripheral for each required type", () => {
        const suction = toolProfile("suction", {
            toolType: ToolType.PEN,
            requiredPeripheralTypes: [NodeType.VACUUM],
        });
        expect(canRunTool(machine({ peripherals: [] }), suction)[0]).toBe(false);
        expect(
            canRunTool(machine({ peripherals: [{ type: NodeType.VACUUM, required: false }] }), suction)[0],
        ).toBe(false);
        expect(
            canRunTool(machine({ peripherals: [{ type: NodeType.VACUUM, required: true }] }), suction)[0],
        ).toBe(true);
    });

    it("lists every missing node in one reason", () => {
        const [ok, reason] = canRunTool(machine({ xPresent: false, aPresent: false }), KNIFE);
        expect(ok).toBe(false);
        expect(reason).toContain("X axis node");
        expect(reason).toContain("A axis node");
    });
});
