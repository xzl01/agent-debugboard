import { act, type ComponentProps } from "react";
import { createRoot } from "react-dom/client";
import { afterEach, describe, expect, it, vi } from "vitest";
import type { SerialAutomationHandle } from "./SerialCard";
import { StartupPowerAnalysis as StartupPowerAnalysisView } from "./StartupPowerAnalysis";
import { PowerRailCatalogProvider } from "./PowerRailCatalog";
import { x12PowerFixture } from "@/lib/power.testFixtures";
import { PowerAnalysisWorkspace } from "./PowerAnalysisWorkspace";
import { j4ReadySnapshot } from "@/lib/j4Serial.testFixtures";

Object.assign(globalThis, { IS_REACT_ACT_ENVIRONMENT: true });

function StartupPowerAnalysis(props: ComponentProps<typeof StartupPowerAnalysisView>) {
  return <PowerRailCatalogProvider outputs={props.outputs} readings={x12PowerFixture().readings}><StartupPowerAnalysisView {...props} /></PowerRailCatalogProvider>;
}

vi.mock("@/lib/i18n", () => ({
  useI18n: () => ({ t: (key: string) => key }),
}));

describe("StartupPowerAnalysis workspace", () => {
  afterEach(() => {
    document.body.replaceChildren();
    localStorage.clear();
    vi.restoreAllMocks();
  });

  it("removes a legacy password and preserves the non-secret settings", () => {
    const key = "linkr-startup-automation-profile-v1";
    const profile = { username: "test", command: "uptime" };
    localStorage.setItem(key, JSON.stringify({ ...profile, password: "legacy" }));
    const host = document.createElement("div");
    const root = createRoot(host);
    act(() => root.render(<StartupPowerAnalysis outputs={x12PowerFixture().outputs} captures={[]} captureState="idle" serialRef={{ current: null }}
      onSetPower={vi.fn(async () => {})} onReadPower={vi.fn(async () => ({ state: "on", currentUa: 0 }))} onArmCapture={vi.fn(async () => {})}
      onStopCapture={vi.fn()} onCancelCapture={vi.fn()} taskControl={{ owner: null, acquire: () => true, release: vi.fn() }} />));
    expect(JSON.parse(localStorage.getItem(key)!)).toEqual(profile);
    act(() => host.querySelector<HTMLButtonElement>('[role="switch"]')!.click());
    expect(host.querySelector<HTMLInputElement>('input[type="password"]')?.value).toBe("");
    act(() => root.unmount());
  });

  it("only power-cycles outputs with a current descriptor and never defaults to an uninstrumented output", () => {
    const host = document.createElement("div"); document.body.append(host); const root = createRoot(host);
    const fixture = x12PowerFixture();
    const setPower = vi.fn(async () => {});
    act(() => root.render(<StartupPowerAnalysis outputs={fixture.outputs} captures={[]} captureState="idle" serialRef={{ current: null }}
      onSetPower={setPower} onReadPower={vi.fn(async () => ({ state: "on", currentUa: 0 }))} onArmCapture={vi.fn(async () => {})}
      onStopCapture={vi.fn()} onCancelCapture={vi.fn()} taskControl={{ owner: null, acquire: () => true, release: vi.fn() }} />));
    const source = host.querySelector("select")!;
    expect([...source.options].map((option) => option.value)).toEqual(fixture.readings.filter((reading) => reading.kind === "current").map((reading) => reading.name));
    expect(source.querySelector('option[value="5v_usb_hub"]')).toBeNull();
    expect(setPower).not.toHaveBeenCalled();
    act(() => root.unmount()); host.remove();
  });

  it("exposes live capture and startup analysis as explicit sibling modes", () => {
    const host = document.createElement("div");
    document.body.append(host);
    const root = createRoot(host);
    const serialRef = {
      current: {
        getState: () => j4ReadySnapshot({ phase: "disconnected" }),
        isConnected: () => false,
        connectedChannels: () => [],
        clear: vi.fn(),
        write: vi.fn(() => Promise.resolve()),
        setAutomationActive: vi.fn(),
        subscribe: vi.fn(() => () => {}),
      } satisfies SerialAutomationHandle,
    };

    act(() => root.render(
      <PowerAnalysisWorkspace
        outputs={[{ name: "5v_out", controllable: true, state: "on", value: 1 }]}
        gpios={[]}
        captureState="idle"
        captureProgress={null}
        captures={[]}
        serialRef={serialRef}
        onSetPower={vi.fn(() => Promise.resolve())}
        onReadPower={vi.fn(() => Promise.resolve({ state: "on", currentUa: 0 }))}
        onArmCapture={vi.fn(() => Promise.resolve())}
        onTriggerCapture={vi.fn()}
        onStopCapture={vi.fn()}
        onCancelCapture={vi.fn()}
        onClearCaptures={vi.fn()}
        taskControl={{ owner: null, acquire: () => true, release: vi.fn() }}
      />
    ));

    const tabs = [...host.querySelectorAll<HTMLButtonElement>('[data-testid="power-analysis-mode-switch"] [role="tab"]')];
    expect(tabs).toHaveLength(2);
    expect(tabs[0]?.textContent).toContain("powerAnalysis.capture");
    expect(tabs[0]?.textContent).toContain("powerAnalysis.captureSummary");
    expect(tabs[1]?.textContent).toContain("powerAnalysis.startup");
    expect(tabs[1]?.textContent).toContain("powerAnalysis.startupSummary");
    expect(tabs[0]?.getAttribute("aria-selected")).toBe("true");

    act(() => tabs[1]?.click());
    expect(tabs[1]?.getAttribute("aria-selected")).toBe("true");
    expect(host.querySelector('#power-analysis-panel-startup')).not.toBeNull();

    act(() => root.unmount());
  });

  it("keeps the execution evidence separate from the editable setup", () => {
    const host = document.createElement("div");
    document.body.append(host);
    const root = createRoot(host);
    const serialRef = {
      current: {
        getState: () => j4ReadySnapshot({ phase: "disconnected" }),
        isConnected: () => false,
        connectedChannels: () => [],
        clear: vi.fn(),
        write: vi.fn(() => Promise.resolve()),
        setAutomationActive: vi.fn(),
        subscribe: vi.fn(() => () => {}),
      } satisfies SerialAutomationHandle,
    };

    act(() => root.render(
      <StartupPowerAnalysis
        outputs={[{ name: "5v_out", controllable: true, state: "off", value: 0 }]}
        captureState="idle"
        captures={[]}
        serialRef={serialRef}
        onSetPower={vi.fn(() => Promise.resolve())}
        onReadPower={vi.fn(() => Promise.resolve({ state: "off", currentUa: 0 }))}
        onArmCapture={vi.fn(() => Promise.resolve())}
        onStopCapture={vi.fn()}
        onCancelCapture={vi.fn()}
        taskControl={{ owner: null, acquire: () => true, release: vi.fn() }}
      />
    ));

    expect(host.querySelector("main")).not.toBeNull();
    expect(host.querySelector("aside")).not.toBeNull();
    expect(host.textContent).toContain("startup.empty.title");
    expect(host.textContent).not.toContain("startup.phase.powering_off");
    expect(host.textContent).not.toContain("startup.phase.capturing");
    expect(host.textContent).toContain("startup.automation.title");
    expect(host.textContent).toContain("startup.start");

    act(() => root.unmount());
  });

  it("locks UART evidence even without auto-login and releases only after cancel and power restore", async () => {
    const host = document.createElement("div");
    document.body.append(host);
    const root = createRoot(host);
    let resolvePowerOff = () => {};
    let resolveRestore = () => {};
    const powerOff = new Promise<void>((resolve) => { resolvePowerOff = resolve; });
    const restore = new Promise<void>((resolve) => { resolveRestore = resolve; });
    let restoringPower = false;
    const onSetPower = vi.fn((_rail: string, on: boolean) => {
      restoringPower = on;
      return on ? restore : powerOff;
    });
    const onCancelCapture = vi.fn();
    const release = vi.fn();
    const setAutomationActive = vi.fn();
    const getSerialState = vi.fn(j4ReadySnapshot);
    const serialRef = {
      current: {
        getState: getSerialState,
        isConnected: () => true,
        connectedChannels: () => ["j4" as const],
        clear: vi.fn(),
        write: vi.fn(() => Promise.resolve()),
        setAutomationActive,
        subscribe: vi.fn(() => () => {}),
      } satisfies SerialAutomationHandle,
    };
    const render = (captureState: "idle" | "recording") => (
      <StartupPowerAnalysis
        outputs={[{ name: "5v_out", controllable: true, state: "on", value: 1 }]}
        captureState={captureState}
        captures={[]}
        serialRef={serialRef}
        onSetPower={onSetPower}
        onReadPower={vi.fn(() => Promise.resolve({ state: restoringPower ? "on" : "off", currentUa: 0 }))}
        onArmCapture={vi.fn(() => Promise.resolve())}
        onStopCapture={vi.fn()}
        onCancelCapture={onCancelCapture}
        taskControl={{ owner: null, acquire: () => true, release }}
      />
    );
    vi.spyOn(window, "confirm").mockReturnValue(true);
    act(() => root.render(render("idle")));

    const start = [...host.querySelectorAll("button")].find((item) => item.textContent?.includes("startup.start"));
    expect(start).toBeDefined();
    getSerialState.mockReturnValueOnce(j4ReadySnapshot({ configuring: true }));
    act(() => start?.click());
    expect(onSetPower).not.toHaveBeenCalled();
    expect(host.textContent).toContain("test.error.serialNotReady");
    act(() => start?.click());
    expect(setAutomationActive).toHaveBeenCalledWith(true, "j4");

    act(() => root.render(render("recording")));
    act(() => root.unmount());
    expect(onCancelCapture).toHaveBeenCalledTimes(1);
    expect(onSetPower).toHaveBeenCalledWith("5v_out", true);
    expect(release).not.toHaveBeenCalled();

    await act(async () => {
      resolveRestore();
      resolvePowerOff();
      await Promise.resolve();
    });
    expect(setAutomationActive).toHaveBeenLastCalledWith(false, "j4");
    expect(release).toHaveBeenCalledWith("startup");
  });

  it("keeps startup mounted by disabling mode changes while its task lock is active", () => {
    const host = document.createElement("div");
    document.body.append(host);
    const root = createRoot(host);
    const serialRef = {
      current: {
        getState: () => j4ReadySnapshot({ phase: "disconnected" }),
        isConnected: () => false,
        connectedChannels: () => [],
        clear: vi.fn(),
        write: vi.fn(() => Promise.resolve()),
        setAutomationActive: vi.fn(),
        subscribe: vi.fn(() => () => {}),
      } satisfies SerialAutomationHandle,
    };
    const render = (owner: "startup" | null) => (
      <PowerAnalysisWorkspace
        outputs={[{ name: "5v_out", controllable: true, state: "on", value: 1 }]}
        gpios={[]}
        captureState="idle"
        captureProgress={null}
        captures={[]}
        serialRef={serialRef}
        onSetPower={vi.fn(() => Promise.resolve())}
        onReadPower={vi.fn(() => Promise.resolve({ state: "on", currentUa: 0 }))}
        onArmCapture={vi.fn(() => Promise.resolve())}
        onTriggerCapture={vi.fn()}
        onStopCapture={vi.fn()}
        onCancelCapture={vi.fn()}
        onClearCaptures={vi.fn()}
        taskControl={{ owner, acquire: () => true, release: vi.fn() }}
      />
    );
    act(() => root.render(render(null)));
    const startupTab = [...host.querySelectorAll('[role="tab"]')].find((tab) =>
      tab.textContent?.includes("powerAnalysis.startup")
    ) as HTMLButtonElement | undefined;
    act(() => startupTab?.click());
    act(() => root.render(render("startup")));

    const captureTab = [...host.querySelectorAll('[role="tab"]')].find((tab) =>
      tab.textContent?.includes("powerAnalysis.capture")
    ) as HTMLButtonElement | undefined;
    expect(captureTab?.disabled).toBe(true);
    expect(host.textContent).toContain("startup.title");
    act(() => root.unmount());
  });
});
