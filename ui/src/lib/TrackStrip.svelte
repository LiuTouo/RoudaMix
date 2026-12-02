<script lang="ts">
  // 軌條:輸入/輸出軌共用。上方為來源、路由與 M/B；下方左錶右 VST 機架，
  // 名稱與類型圖示顯示於頂部識別色帶。engine 溝通自含(ipc 直呼),App 只餵狀態。
  import MeterCanvas from "./MeterCanvas.svelte";
  import { fade } from "svelte/transition";
  import { powerOff, powerOn, trackIcons } from "./icons";
  import { mountDragGhost, removeDragGhost } from "./ghost";
  import { open as openFile } from "@tauri-apps/plugin-dialog";
  import { engineCommand } from "./protocol-commands.generated";
  import { cssColor, destCandidates, matteColor, parseColor, sidechainCandidates, stripOfTrack, type MeterStripView } from "./tracks";
  import { MutationQueue, mutKey } from "./mutations";
  import { reorderLane } from "./laneOrder";
  import { dragShift as laneShift, dropPosFromY } from "./laneView";
  import { pluginMenuItems, type PluginMenuItem } from "./pluginMenu";
  import { pluginTransfer, PLUGIN_DRAG_TYPE, beginPluginDrag, endPluginDrag,
    copyPlugin, pastePlugin, duplicatePlugin } from "./pluginTransfer";
  import {
    beginLatencyPolicy,
    beginMonitorBypass,
    finishLatencyPolicy,
    finishMonitorBypass,
    initialLatencyPolicy,
    initialMonitorBypass,
    isLatencyPolicyPending,
    isMonitorBypassPending,
    latencyPolicyValue,
    monitorBypassValue,
    reconcileLatencyPolicy,
    reconcileMonitorBypass,
    type LatencyPolicyState,
    type MonitorBypassState,
    type OutputLatencyPolicy,
  } from "./latencyControls";
  import { errorText, friendlyError } from "./errors";
  import AppPicker from "./AppPicker.svelte";
  import PluginPicker from "./PluginPicker.svelte";
  import SourcePicker from "./SourcePicker.svelte";
  import DestinationSelect from "./DestinationSelect.svelte";
  import ConfirmDialog from "./ConfirmDialog.svelte";
  import type {
    AudioApp,
    CaptureDevice,
    DeviceInfo,
    RackSlot,
    RenderDevice,
    ScanFailure,
    ScanModule,
    Track,
  } from "./types";

  let {
    track,
    tracks,
    devices,
    selectedDeviceKey,
    meterView = {},
    metered = true,
    latencyEnabled = false,
    pluginCopyEnabled = false,
    trackDuplicateEnabled = false,
    loudnessEnabled = false,
    loudnessOpen = false,
    onLoudnessOpen,
    // 掃描 job 由 App 統一跑(共用 registry,所有軌同一份清單;進度/取消也在 App)
    scanModules = [],
    scanFailed = [],
    scanRunning = false,
    scanProgress = null,
    scanNotice = "",
    onStartScan,
    scanReady = false,
    onCancelScan,
    openMenu,
    notify,
    /** 拖曳滑動預覽:本卡位移(px);拖曳中才非 0。transition 由 dragActive 閘門 */
    dragShift = 0,
    dragActive = false,
    dragging = false,
    /** 新增軌淡入時長(ms);0 = 不播。由 App 的 justAddedIds 閘門控制,虛擬化捲動重建不誤觸發 */
    introMs = 0,
    /** VST sidecar 展開中(App 持有 per-track 狀態 + localStorage 記憶) */
    vstOpen = false,
    onVstToggle = undefined,
  }: {
    track: Track;
    tracks: Track[];
    devices: DeviceInfo[];
    selectedDeviceKey: string;
    meterView?: MeterStripView;
    metered?: boolean;
    latencyEnabled?: boolean;
    pluginCopyEnabled?: boolean;
    trackDuplicateEnabled?: boolean;
    loudnessEnabled?: boolean;
    loudnessOpen?: boolean;
    onLoudnessOpen?: (trackId: number, trigger: HTMLButtonElement) => void;
    scanModules?: ScanModule[];
    scanFailed?: ScanFailure[];
    scanRunning?: boolean;
    scanProgress?: { done: number; total: number } | null;
    scanNotice?: string;
    onStartScan: () => Promise<boolean>;
    scanReady?: boolean;
    onCancelScan: () => void;
    /** P2-M:請求右鍵選單(App 持有全域 ContextMenu;{x,y} + items) */
    openMenu: (x: number, y: number, label: string, items: PluginMenuItem[]) => void;
    /** open_editor 失敗(如 plugin 沒有編輯器)走 App 頂層通知泡泡,不留在音軌下的錯誤列 */
    notify?: (kind: "error" | "info", msg: string, raw?: string) => void;
    dragShift?: number;
    dragActive?: boolean;
    dragging?: boolean;
    introMs?: number;
    vstOpen?: boolean;
    onVstToggle?: () => void;
  } = $props();

  let err = $state("");
  let pluginPickerOpen = $state(false);
  // WASAPI render 裝置清單(focus 時拉,保持常新)
  let renderDevices = $state<RenderDevice[]>([]);
  // M6:capture(麥克風)裝置清單(focus 時拉;空 deviceId = 預設麥克風)
  let captureDevices = $state<CaptureDevice[]>([]);
  // P2-N:刪除確認(track/plugin);系統輸出軌不可刪(engine 權威)
  let confirmBox = $state<{ title: string; impact: string[]; confirmLabel: string } | null>(null);
  let pendingDelete: (() => void) | null = null;
  let monitorBypassState = $state<MonitorBypassState>(initialMonitorBypass());
  let latencyPolicyState = $state<LatencyPolicyState>(initialLatencyPolicy());
  // P1-C:app 軌程序選擇器(needsRebind / 程序死亡重綁)
  let pickerOpen = $state(false);

  // P1-B:本軌命令序列化 + latest-wins(連點 mute/bypass/dests 不會用 stale
  // props 互蓋);錯誤進 err 顯示,engine 權威 status event 會把實際值帶回
  const mq = new MutationQueue((_, e) => (err = friendlyError(e).friendly));

  // placeholder(missing/broken)槽:黯淡顯示 + 重試/重新定位/移除
  const isPh = (s: RackSlot) => s.availability !== undefined && s.availability !== "ok";
  const phLabel = (s: RackSlot) =>
    s.availability === "missing" ? "遺失" : s.availability === "deferred" ? "bypass 中·未載入" : "載入失敗";

  const dev = $derived(devices.find((d) => d.deviceKey === selectedDeviceKey) ?? null);
  // 來源編碼同舊 select:"" 無 / "N" ASIO pair / "mN" 單聲 / "mic:<id|default>"
  const sourceValue = $derived(
    track.source?.type === "asioIn"
      ? track.source.mono
        ? `m${track.source.channel}`
        : String(track.source.channel)
      : track.source?.type === "wasapiIn"
        ? `mic:${track.source.deviceId || "default"}`
        : "",
  );
  const isOutput = $derived(track.kind === "output");
  const identityIcon = $derived(track.systemRole ? trackIcons[track.systemRole]
    : track.kind !== "audio" ? trackIcons[track.kind]
    : track.source?.type === "wasapiIn" ? trackIcons.mic
    : track.source?.type === "sine" ? trackIcons.sine : trackIcons.audio);
  const basename = (p: string) => p.split(/[\\/]/).pop() ?? p;
  $effect(() => {
    const reconciled = reconcileMonitorBypass(
      monitorBypassState,
      track.plugins.map((slot) => [slot.instanceId, slot.monitorBypassed ?? false] as const),
    );
    if (reconciled !== monitorBypassState) monitorBypassState = reconciled;
    const latencyPolicy = reconcileLatencyPolicy(
      latencyPolicyState,
      track.latencyPolicy ?? "fullPdc",
    );
    if (latencyPolicy !== latencyPolicyState) latencyPolicyState = latencyPolicy;
  });
  const shownMonitorBypass = (slot: RackSlot) =>
    monitorBypassValue(monitorBypassState, slot.instanceId, slot.monitorBypassed ?? false);
  const shownLatencyPolicy = () =>
    latencyPolicyValue(latencyPolicyState, track.latencyPolicy ?? "fullPdc");
  const monitorBypassBusy = $derived(track.plugins.some((slot) => isMonitorBypassPending(monitorBypassState, slot.instanceId)));

  // ASIO pair 選項:基底偶數 ch,顯示「1/2 名稱」
  function pairOptions(names: string[], dir: "in" | "out") {
    const opts: { value: number; label: string }[] = [];
    for (let ch = 0; ch + 1 < names.length; ch += 2) {
      opts.push({ value: ch, label: `${ch + 1}/${ch + 2} ${names[ch]}` });
    }
    if (opts.length === 0 && (dir === "in" ? (dev?.maxIn ?? 0) : (dev?.maxOut ?? 0)) >= 2) {
      const n = dir === "in" ? (dev?.maxIn ?? 0) : (dev?.maxOut ?? 0);
      for (let ch = 0; ch + 1 < n; ch += 2) opts.push({ value: ch, label: `${ch + 1}/${ch + 2}` });
    }
    return opts;
  }

  async function setSource(value: string) {
    err = "";
    try {
      if (value === "") {
        await engineCommand("track_set_source", { trackId: track.trackId, source: null });
      } else if (value.startsWith("mic:")) {
        // M6:麥克風來源(mic:default → 空 deviceId = 預設麥克風)
        const id = value.slice(4);
        await engineCommand("track_set_source", {
          trackId: track.trackId,
          source: { type: "wasapiIn", deviceId: id === "default" ? "" : id },
        });
      } else if (value.startsWith("m")) {
        // 單聲道來源:m{ch} → 單 ch 複製到 L/R(mic 監聽兩耳)
        await engineCommand("track_set_source", {
          trackId: track.trackId,
          source: { type: "asioIn", channel: Number(value.slice(1)), mono: true },
        });
      } else {
        await engineCommand("track_set_source", {
          trackId: track.trackId,
          source: { type: "asioIn", channel: Number(value) },
        });
      }
    } catch (e) {
      err = errorText(e);
    }
  }

  async function loadRenderDevices() {
    try {
      const r = await engineCommand("list_render_devices", {});
      renderDevices = (r.devices as RenderDevice[]) ?? [];
    } catch (e) {
      err = errorText(e);
    }
  }

  // M6:mic 裝置清單(source select focus 時拉)
  async function loadCaptureDevices() {
    try {
      const r = await engineCommand("list_capture_devices", {});
      captureDevices = (r.devices as CaptureDevice[]) ?? [];
    } catch (e) {
      err = errorText(e);
    }
  }

  // ---- P1-C:app 軌來源 = 程序選擇器(不猜 PID)----
  // needsRebind = session 載入後只有名字、還沒有有效 runtime pid
  const needsRebind = $derived(track.kind === "app" && (track.source === null || track.source.type !== "app" || track.source.pid === 0));

  function pickApp(pid: number, name: string) {
    err = "";
    mq.run(mutKey.track(track.trackId), "source", () =>
      engineCommand("track_set_source", {
        trackId: track.trackId,
        source: { type: "app", pid, name },
      }),
    );
  }
  function clearApp() {
    err = "";
    mq.run(mutKey.track(track.trackId), "source", () =>
      engineCommand("track_set_source", { trackId: track.trackId, source: null }),
    );
  }

  async function setOutput(value: string) {
    err = "";
    try {
      if (value === "") {
        await engineCommand("track_set_output", { trackId: track.trackId, output: null });
      } else if (value.startsWith("asio:")) {
        await engineCommand("track_set_output", {
          trackId: track.trackId,
          output: { type: "asioOut", channel: Number(value.slice(5)) },
        });
      } else {
        await engineCommand("track_set_output", {
          trackId: track.trackId,
          output: { type: "wasapi", deviceId: value.slice(7) },
        });
      }
    } catch (e) {
      err = errorText(e);
    }
  }

  /** P1-B:dests 本地疊加 —— 命令在飛時繼續勾選,以「本地最新 + 引擎回報」計算,
   *  使用者最後意圖不被 stale props 蓋掉;失敗 = err + engine 權威 status 對齊 */
  let destsLocal = $state<number[] | null>(null);
  let destRequest = 0;
  $effect(() => {
    // engine 廣播追上本地值(或本地無疊加)= 清疊加
    if (destsLocal !== null && arraysEqual(track.dests, destsLocal)) destsLocal = null;
  });
  const shownDests = $derived(destsLocal ?? track.dests);
  async function toggleDest(destId: number, checked: boolean) {
    err = "";
    const request = ++destRequest;
    const base = shownDests;
    const dests = checked ? [...new Set([...base, destId])] : base.filter((d) => d !== destId);
    destsLocal = dests;
    const result = await mq.run(mutKey.track(track.trackId), "dests", () =>
      engineCommand("track_set_dests", { trackId: track.trackId, dests }),
    );
    // 舊請求的失敗不能覆蓋後續勾選；最後一筆失敗才退回引擎回報值。
    if (result.status === "failed" && request === destRequest) destsLocal = null;
  }
  function arraysEqual(a: number[], b: number[]): boolean {
    return a.length === b.length && a.every((v, i) => v === b[i]);
  }

  // 輸入軌快速勾選:系統輸出(監聽/串流)直接列在軌條上,popup 不重複列出;
  // 勾選與「輸出到」共用 toggleDest/shownDests(engine 保證每 role 恰好一條,這裡僅防禦)
  const inputStrip = $derived(track.kind === "audio" || track.kind === "app");
  const sysOuts = $derived(
    inputStrip
      ? [tracks.find((t) => t.systemRole === "monitor"), tracks.find((t) => t.systemRole === "stream")]
          .filter((t) => t !== undefined)
      : [],
  );
  const sysLabel = (t: Track) => (t.systemRole === "monitor" ? "監聽" : "串流");
  const appMonitorWarned = $derived(
    track.kind === "app" &&
      shownDests.includes(tracks.find((t) => t.systemRole === "monitor")?.trackId ?? -1),
  );

  /** 側鏈來源(fx 軌):與 dests 同款的本地疊加 + latest-wins;
   *  engine 回報的是 fx 軌的來源清單(status tracks[].sidechain) */
  let sidechainLocal = $state<number[] | null>(null);
  let sidechainRequest = 0;
  $effect(() => {
    const reported = track.sidechain ?? [];
    if (sidechainLocal !== null && arraysEqual(reported, sidechainLocal)) sidechainLocal = null;
  });
  const shownSidechain = $derived(sidechainLocal ?? (track.sidechain ?? []));
  async function toggleSidechain(sourceId: number, checked: boolean) {
    err = "";
    const request = ++sidechainRequest;
    const base = shownSidechain;
    const sources = checked
      ? [...new Set([...base, sourceId])]
      : base.filter((s) => s !== sourceId);
    sidechainLocal = sources;
    const result = await mq.run(mutKey.track(track.trackId), "sidechain", () =>
      engineCommand("track_set_sidechain", { trackId: track.trackId, sources }),
    );
    if (result.status === "failed" && request === sidechainRequest) sidechainLocal = null;
  }

  async function setColor(css: string) {
    err = "";
    try {
      await engineCommand("track_set", { trackId: track.trackId, color: parseColor(css) });
    } catch (e) {
      err = errorText(e);
    }
  }
  // 換色即時預覽:拖動調色盤時本地疊加即時上色(整條軌帶同步變色)，60ms 節流
  // 送 engine(gain 拖曳同款模式)；關閉 picker 的 onchange 補最終值。
  // Esc 取消：oncancel 清疊加；未支援的環境由下一次權威 status 對齊。
  let dragColor = $state<number | null>(null);
  let lastColorSent = 0;
  const shownColor = $derived(dragColor ?? track.color);
  function previewColor(css: string) {
    dragColor = parseColor(css);
    const now = performance.now();
    if (now - lastColorSent >= 60) {
      lastColorSent = now;
      void setColor(css);
    }
  }
  async function commitColor(css: string) {
    dragColor = null;
    lastColorSent = 0;
    await setColor(css);
  }

  // 音量:拖曳中顯示本地值(thumb 不被 telemetry 回推拉回),60ms 節流送 engine
  let dragGain = $state<number | null>(null);
  let lastSent = 0;
  const shownGain = $derived(dragGain ?? track.gain);

  async function sendGain(v: number) {
    err = "";
    try {
      await engineCommand("track_set", { trackId: track.trackId, gain: v });
    } catch (e) {
      err = errorText(e);
    }
  }

  // 拖曳/滾輪時在滑鼠旁顯示當前數值(input 事件無座標,用 pointer 事件)
  let tip = $state<{ x: number; y: number; v: number } | null>(null);
  let tipTimer: ReturnType<typeof setTimeout> | undefined;
  let faderHeld = false;
  function showTip(x: number, y: number, v: number, sticky = true) {
    tip = { x, y, v };
    clearTimeout(tipTimer);
    if (!sticky) tipTimer = setTimeout(() => (tip = null), 600); // 滾輪 = 顯示後自動收
  }
  function onFaderDown(e: PointerEvent) {
    faderHeld = true;
    showTip(e.clientX, e.clientY, shownGain);
  }
  function onFaderMove(e: PointerEvent) {
    if (faderHeld) showTip(e.clientX, e.clientY, shownGain);
  }
  function onFaderUp() {
    faderHeld = false;
    tip = null;
  }

  function onGainInput(e: Event) {
    const v = Number((e.currentTarget as HTMLInputElement).value);
    dragGain = v;
    const now = performance.now();
    if (now - lastSent >= 60) {
      lastSent = now;
      void sendGain(v); // leading throttle;尾隨由 onchange 補送
    }
  }
  function onGainChange(e: Event) {
    tip = null;
    void sendGain(Number((e.currentTarget as HTMLInputElement).value));
  }
  function onGainClick(e: MouseEvent) {
    if (e.ctrlKey) {
      lastSent = performance.now();
      dragGain = 1; // ctrl+左鍵 = 恢復預設 1.0
      showTip(e.clientX, e.clientY, 1, false);
      void sendGain(1);
    }
  }
  let wheelTimer: ReturnType<typeof setTimeout> | undefined;
  function onGainWheel(e: WheelEvent) {
    e.preventDefault(); // 滾輪在推桿上 = 調音量,不捲頁面
    const cur = dragGain ?? track.gain;
    const v = Math.max(0, Math.min(1.5, cur - Math.sign(e.deltaY) * 0.02));
    dragGain = v;
    showTip(e.clientX, e.clientY, v, false);
    const now = performance.now();
    if (now - lastSent >= 60) {
      lastSent = now;
      void sendGain(v);
    } else {
      // 尾隨補送:最後幾格不能被 throttle 吃掉(engine 要追上 dragGain)
      clearTimeout(wheelTimer);
      wheelTimer = setTimeout(() => {
        lastSent = performance.now();
        void sendGain(dragGain ?? v);
      }, 70);
    }
  }
  // engine 廣播的 gain 追上本地值才清,thumb 不回跳
  $effect(() => {
    if (dragGain !== null && Math.abs(track.gain - dragGain) < 0.005) dragGain = null;
  });

  function setMute(mute: boolean) {
    err = "";
    mq.run(mutKey.track(track.trackId), "mute", () =>
      engineCommand("track_set", { trackId: track.trackId, mute }),
    );
  }

  function setFollowSystemVolume(followSystemVolume: boolean) {
    err = "";
    mq.run(mutKey.track(track.trackId), "followVolume", () =>
      engineCommand("track_set", { trackId: track.trackId, followSystemVolume }),
    );
  }

  // ---- 雙擊改名(engine track_set 已支援 name)----
  let editing = $state(false);
  let draft = $state("");
  let nameInput: HTMLInputElement | undefined = $state();

  function startEdit() {
    draft = track.name;
    editing = true;
  }
  function commitName() {
    if (!editing) return; // 防 Esc 移除編輯框後 blur 二次送出
    editing = false;
    const n = draft.trim();
    if (n && n !== track.name) {
      err = "";
      engineCommand("track_set", { trackId: track.trackId, name: n }).catch(
        (e) => (err = errorText(e)),
      );
    }
  }
  $effect(() => {
    if (editing) nameInput?.select();
  });

  /** P2-N:刪除前確認 + 影響清單。不做假 Undo —— plugin instance 的內部 state
   *  無法安全還原;刪除快照(整軌 JSON)留在 console,是日後 command-snapshot
   *  Undo 的資料基礎(見 contracts/undo-snapshot-design.md)。 */
  function removeTrack() {
    if (track.systemRole) return; // 系統輸出不可刪(engine 端權威擋)
    const downstream = tracks.filter((t) => t.dests.includes(track.trackId));
    const impact = [
      `刪除軌道「${track.name}」(${track.kind})`,
      track.plugins.length > 0 ? `含 ${track.plugins.length} 個 plugin（含參數）` : null,
      downstream.length > 0
        ? `移除 ${downstream.length} 條對此軌的路由（${downstream.map((t) => t.name).join("、")}）`
        : null,
    ].filter((x): x is string => x !== null);
    pendingDelete = async () => {
      err = "";
      try {
        // 刪除快照(未來 Undo 的還原材料;不做恢復 UI)
        console.info("[undo-snapshot] track_remove", JSON.stringify(track));
        await engineCommand("track_remove", { trackId: track.trackId });
      } catch (e) {
        err = friendlyError(e).friendly;
      }
    };
    confirmBox = { title: "刪除軌道?", impact, confirmLabel: "刪除" };
  }

  function removePlugin(id: number) {
    const slot = track.plugins.find((s) => s.instanceId === id);
    const impact = [
      `從「${track.name}」移除 plugin「${slot?.name ?? id}」`,
      "參數與狀態一併刪除，無法還原",
    ];
    pendingDelete = async () => {
      err = "";
      try {
        if (slot) console.info("[undo-snapshot] remove_plugin", JSON.stringify(slot));
        await engineCommand("remove_plugin", { instanceId: id });
      } catch (e) {
        err = friendlyError(e).friendly;
      }
    };
    confirmBox = { title: "移除 plugin?", impact, confirmLabel: "移除" };
  }

  function answerConfirm(yes: boolean) {
    const go = pendingDelete;
    confirmBox = null;
    pendingDelete = null;
    if (yes && go) void go();
  }

  // ---- VST 鏈 ----

  function bypass(slot: RackSlot) {
    err = "";
    mq.run(mutKey.plugin(slot.instanceId), "bypass", () =>
      engineCommand("set_bypass", {
        instanceId: slot.instanceId,
        bypassed: !slot.bypassed,
      }),
    );
  }

  // 全軌 bypass:只作用於非 placeholder 插件。
  // 記憶恢復:按下時記住啟用中的插件,再按一次只恢復這些,而非全部開啟。
  const rackPlugins = $derived(track.plugins.filter((s) => !isPh(s)));
  const allBypassed = $derived(rackPlugins.length > 0 && rackPlugins.every((s) => s.bypassed));
  let bypassMemory: number[] | null = $state(null); // bypass 當下啟用中的 instanceId
  const bypassLatched = $derived(bypassMemory !== null);

  function bypassAll() {
    err = "";
    if (bypassMemory) {
      // 恢復:只打開記憶中啟用的插件;期間手動/新增的其他插件維持現狀
      const ids = bypassMemory;
      bypassMemory = null;
      for (const slot of rackPlugins) {
        if (!slot.bypassed || !ids.includes(slot.instanceId)) continue;
        mq.run(mutKey.plugin(slot.instanceId), "bypass", () =>
          engineCommand("set_bypass", {
            instanceId: slot.instanceId,
            bypassed: false,
          }),
        );
      }
      return;
    }
    if (allBypassed) {
      // 無記憶(如檢視切換重掛載)且全 bypass:退回舊行為,全部啟用
      for (const slot of rackPlugins) {
        if (!slot.bypassed) continue;
        mq.run(mutKey.plugin(slot.instanceId), "bypass", () =>
          engineCommand("set_bypass", {
            instanceId: slot.instanceId,
            bypassed: false,
          }),
        );
      }
      return;
    }
    bypassMemory = rackPlugins.filter((s) => !s.bypassed).map((s) => s.instanceId);
    for (const slot of rackPlugins) {
      if (slot.bypassed) continue;
      mq.run(mutKey.plugin(slot.instanceId), "bypass", () =>
        engineCommand("set_bypass", {
          instanceId: slot.instanceId,
          bypassed: true,
        }),
      );
    }
  }

  async function monitorBypass(slot: RackSlot) {
    const request = beginMonitorBypass(
      monitorBypassState,
      slot.instanceId,
      slot.monitorBypassed ?? false,
    );
    if (!request.command) return;
    err = "";
    monitorBypassState = request.state;
    let outcome: "confirmed" | "rejected" = "confirmed";
    try {
      await engineCommand("set_monitor_bypass", request.command);
    } catch (e) {
      outcome = "rejected";
      err = friendlyError(e).friendly;
    } finally {
      monitorBypassState = finishMonitorBypass(
        monitorBypassState,
        slot.instanceId,
        outcome,
      );
    }
  }

  async function setLatencyPolicy(policy: OutputLatencyPolicy) {
    const request = beginLatencyPolicy(
      latencyPolicyState,
      track.latencyPolicy ?? "fullPdc",
      policy,
    );
    if (!request.requested) return;
    err = "";
    latencyPolicyState = request.state;
    let outcome: "confirmed" | "rejected" = "confirmed";
    try {
      await engineCommand("track_set_output_latency_policy", {
        trackId: track.trackId,
        policy: request.requested,
      });
    } catch (e) {
      outcome = "rejected";
      err = friendlyError(e).friendly;
    } finally {
      latencyPolicyState = finishLatencyPolicy(latencyPolicyState, outcome);
    }
  }

  // 開啟即忘:關閉由 plugin 原生視窗自己做(engine 端冪等);失敗 = 頂層通知泡泡
  async function openEditor(slot: RackSlot) {
    try {
      await engineCommand("open_editor", { instanceId: slot.instanceId });
    } catch (e) {
      const f = friendlyError(e);
      notify?.("error", f.friendly, f.raw);
    }
  }

  // ---- 插件自訂名稱(右鍵選單「重新命名」/ F2;空白 = 恢復原名;engine 權威)----
  let renamingId = $state<number | null>(null);
  let renameDraft = $state("");
  let renameInput: HTMLInputElement | undefined = $state();

  function startRename(slot: RackSlot) {
    renameDraft = slot.name;
    renamingId = slot.instanceId;
  }
  function commitRename() {
    if (renamingId === null) return; // 防 Esc 取消後 blur 二次送出
    const id = renamingId;
    renamingId = null;
    const reported = track.plugins.find((s) => s.instanceId === id)?.name;
    const n = renameDraft.trim();
    if (reported === undefined || n === reported) return; // 沒改 = 不送
    err = "";
    mq.run(mutKey.plugin(id), "name", () =>
      engineCommand("set_plugin_name", { instanceId: id, name: n }),
    );
  }
  $effect(() => {
    if (renamingId !== null) renameInput?.select();
  });

  // ---- VST 鏈拖曳排序(move_plugin = erase+insert 最終位置;▲▼ 已移除)----
  const plugDrag = $derived($pluginTransfer.drag?.instanceId ?? null);
  let plugDropAt = $state<number | null>(null); // 插入位(chain index)
  let plugPitch = $state(0); // 拖曳中量到的列距(px);0 = 無滑動預覽
  $effect(() => { if (!$pluginTransfer.drag) { plugDropAt = null; plugPitch = 0; } });
  // 幾何只在拿起當下量一次(該刻尚無任何預覽 transform = 純 layout),之後 dragover
  // 的落點全用這組常數純算。若即時量 rect,量到的是被自己位移/transition 中的列,
  // 量測→位移→再量測互相回饋,落點會來回亂跳。
  let plugRowH = 0; // 單列高(px;translateY 不影響高度,量一次即可)
  let plugBaseOffset = 0; // 首列頂端相對 .vstlist 頂端的位移(.vstlist 永不被 transform)
  function measurePlugGeometry() {
    const rows = vstBox?.querySelectorAll<HTMLElement>(".vstlist > .plug") ?? [];
    const r0 = rows[0]?.getBoundingClientRect();
    const list = rows[0]?.parentElement;
    if (rows.length > 0 && r0) {
      plugRowH = r0.height;
      plugPitch = rows.length > 1 ? rows[1].getBoundingClientRect().top - r0.top : r0.height + 2;
      plugBaseOffset = list ? r0.top - list.getBoundingClientRect().top : 0;
    } else {
      plugRowH = 0;
      plugPitch = 0;
      plugBaseOffset = 0;
    }
  }

  function onPlugDragStart(e: DragEvent, slot: RackSlot) {
    if ($pluginTransfer.busy || (e.target as HTMLElement).closest?.("button, input")) {
      e.preventDefault(); // 電源/移除鈕不開拖曳
      return;
    }
    e.stopPropagation(); // 別 bubble 到 lane 的軌道拖曳(會蓋 ghost + 誤開軌道排序)
    beginPluginDrag({ instanceId: slot.instanceId, trackId: track.trackId, copyable: !isPh(slot) });
    plugDropAt = null;
    measurePlugGeometry(); // 拿起當下量一次;拖曳中不再碰 rect
    e.dataTransfer?.setData(PLUGIN_DRAG_TYPE, String(slot.instanceId));
    if (e.dataTransfer) {
      e.dataTransfer.effectAllowed = pluginCopyEnabled && !isPh(slot) ? "copyMove" : "move";
      const row = (e.target as HTMLElement).closest<HTMLElement>(".plug");
      if (row) {
        // 機架列小,不釘按住點(游標正好蓋住內容):負 grab = 幽靈整體挪到
        // 游標右下 14px;fit content = 寬度隨名稱撐開,完整名稱不被窄欄裁切;
        // 落點判定仍以指標為準,不受偏移影響
        mountDragGhost(e.dataTransfer, row, row.offsetWidth || 170, { x: -14, y: -14 }, "content");
      }
    }
  }
  function onPlugDragOver(e: DragEvent) {
    const source = $pluginTransfer.drag;
    if (!source || !e.dataTransfer) return;
    e.stopPropagation();
    const copying = source.trackId !== track.trackId;
    if ($pluginTransfer.busy || (copying && (!pluginCopyEnabled || !source.copyable))) {
      plugDropAt = null;
      e.dataTransfer.dropEffect = "none";
      return;
    }
    e.preventDefault();
    const rows = [...(e.currentTarget as HTMLElement).querySelectorAll<HTMLElement>(".vstlist > .plug")];
    if (plugPitch === 0) measurePlugGeometry(); // 跨軌複製第一回:此刻尚無位移,量到純 layout
    // 落點純算:拿起時量好的列距/列高 + 永不被 transform 的 .vstlist 頂端。
    const list = rows[0]?.parentElement;
    const base = list ? list.getBoundingClientRect().top + plugBaseOffset : 0;
    const pos = dropPosFromY(e.clientY, base, plugRowH, plugPitch, rows.length);
    const from = track.plugins.findIndex((slot) => slot.instanceId === plugDrag);
    // 原位上下緣均不會改變排序，不顯示誤導的有效落點。
    const moves = copying || (from >= 0 && pos !== from && pos !== from + 1);
    plugDropAt = moves ? pos : null;
    e.dataTransfer.dropEffect = moves ? (copying ? "copy" : "move") : "none";
  }
  function onPlugDragLeave(e: DragEvent) {
    const target = e.relatedTarget;
    if (!(target instanceof Node) || !(e.currentTarget as HTMLElement).contains(target)) plugDropAt = null;
  }
  // 滑動預覽:拖曳中各列依插入位的位移;非拖曳或原位全 0。外部複製 from = -1
  function plugShift(i: number): number {
    if (!plugPitch || plugDropAt === null) return 0;
    return laneShift(i, track.plugins.findIndex((slot) => slot.instanceId === plugDrag), plugDropAt, plugPitch);
  }
  function onPlugDrop(e: DragEvent) {
    const source = $pluginTransfer.drag;
    if (!source) return;
    e.preventDefault();
    e.stopPropagation();
    onPlugDragOver(e); // 放下位置與當下顯示的插入位使用同一個判定。
    const from = track.plugins.findIndex((s) => s.instanceId === plugDrag);
    // 幽靈落定(與音軌同款):滑向被拖曳列(同軌;rect 含預覽位移 = 最終槽位)或
    // 插入點前一列(跨軌)後淡出。須在清空 plugDropAt/plugPitch 前量 rect。
    const rows = vstBox?.querySelectorAll<HTMLElement>(".vstlist > .plug") ?? [];
    const target = from >= 0
      ? rows[from] ?? null
      : plugDropAt !== null
        ? rows[plugDropAt - 1] ?? vstBox?.querySelector<HTMLElement>(".empty-slot") ?? null
        : null;
    if (source.trackId !== track.trackId && plugDropAt !== null) {
      void runPluginTransfer(() => duplicatePlugin(source.instanceId, track.trackId, plugDropAt!));
    } else if (from >= 0 && plugDropAt !== null) {
      let ni = plugDropAt > from ? plugDropAt - 1 : plugDropAt; // 先移除造成左移要補回
      ni = Math.max(0, Math.min(ni, track.plugins.length - 1));
      if (ni !== from) {
        err = "";
        engineCommand("move_plugin", { instanceId: source.instanceId, newIndex: ni }).catch(
          (e2) => (err = errorText(e2)),
        );
      }
    }
    removeDragGhost(); // 直接放入：放下即移除，無滑入/淡出動畫
    endPluginDrag();
    plugDropAt = null;
    plugPitch = 0;
  }
  function onPlugDragEnd() {
    endPluginDrag();
    plugDropAt = null;
    plugPitch = 0;
    removeDragGhost();
  }

  async function runPluginTransfer(action: () => Promise<void>) {
    err = "";
    try { await action(); } catch (e) { err = errorText(e); }
  }
  function pasteAt(afterId?: number) {
    const index = afterId === undefined ? track.plugins.length
      : track.plugins.findIndex((slot) => slot.instanceId === afterId) + 1;
    if (afterId !== undefined && index === 0) return;
    void runPluginTransfer(() => pastePlugin(track.trackId, index));
  }
  function rackMenu(e: MouseEvent | KeyboardEvent) {
    if (!pluginCopyEnabled || (e.target as HTMLElement).closest(".plug, button, input")) return;
    e.preventDefault();
    e.stopPropagation();
    const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
    openMenu("clientX" in e ? e.clientX : rect.left, "clientY" in e ? e.clientY : rect.top,
      `${track.name} 的 VST 機架`, [{ label: "貼上",
        disabled: !$pluginTransfer.clipboard || $pluginTransfer.busy, run: () => pasteAt() }]);
  }
  function pluginMenuKey(e: KeyboardEvent, slot?: RackSlot) {
    if (slot && e.key === "F2" && e.target === e.currentTarget) {
      e.preventDefault(); e.stopPropagation();
      startRename(slot);
      return;
    }
    if (e.key !== "ContextMenu" && !(e.shiftKey && e.key === "F10")) return;
    if (e.target instanceof HTMLInputElement) return;
    if (slot) {
      e.preventDefault(); e.stopPropagation();
      const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
      plugMenu({ clientX: rect.left, clientY: rect.top }, slot);
    } else rackMenu(e);
  }

  // ---- placeholder 回收:重試載入(原路徑)/重新定位(挑新檔,同 instanceId 原位)----
  async function retryPlugin(slot: RackSlot) {
    err = "";
    try {
      await engineCommand("retry_plugin", { instanceId: slot.instanceId });
    } catch (e) {
      err = errorText(e);
    }
  }
  async function relocatePlugin(slot: RackSlot) {
    err = "";
    try {
      const p = await openFile({
        title: "重新定位 plugin",
        multiple: false,
        directory: false,
        filters: [{ name: "VST3", extensions: ["vst3"] }],
      });
      if (!p) return;
      await engineCommand("retry_plugin", { instanceId: slot.instanceId, path: p });
    } catch (e) {
      err = errorText(e);
    }
  }

  // 機架 DOM 引用(sidecar 內);插件拖曳幾何量測用
  let vstBox = $state<HTMLDivElement | null>(null);

  async function addPlugin(path: string, classId: string) {
    err = "";
    // 選擇器保留搜尋狀態並呈現錯誤，成功才關閉；registry 仍由 App 共用。
    await engineCommand("add_plugin", { trackId: track.trackId, path, classId });
  }

  // ---- P2-M:右鍵選單(移到最前/最後/上移/下移;拖曳之外的可發現路徑)----

  // 同帶群組(輸入 vs 輸出);move 語意 = 帶內重排
  const lanePeers = $derived(
    tracks.filter((t) => (track.kind === "output") === (t.kind === "output")),
  );
  function laneMove(to: "first" | "last" | "up" | "down") {
    const i = lanePeers.findIndex((t) => t.trackId === track.trackId);
    if (i < 0) return;
    let pos: number;
    if (to === "first") pos = 0;
    else if (to === "last") pos = lanePeers.length;
    else if (to === "up") {
      if (i === 0) return;
      pos = i - 1;
    } else {
      if (i >= lanePeers.length - 1) return;
      pos = i + 2; // 插到下一條之後(erase 補回後 = i+1)
    }
    const reordered = reorderLane(
      tracks.map((t) => t.trackId),
      lanePeers.map((t) => t.trackId),
      track.trackId,
      pos,
    );
    const masterIdx = reordered.indexOf(track.trackId);
    err = "";
    mq.run(mutKey.track(track.trackId), "move", () =>
      engineCommand("track_move", { trackId: track.trackId, newIndex: masterIdx }),
    );
  }
  function duplicateTrack() {
    err = "";
    mq.run(mutKey.track(track.trackId), "duplicate", () =>
      engineCommand("duplicate_track", { trackId: track.trackId }),
    );
  }
  function trackMenu(e: MouseEvent) {
    // 系統輸出軌(監聽/串流)每 session 恰各一,不可複製/移除(engine 也擋)
    openMenu(e.clientX, e.clientY, `軌道「${track.name}」操作`, [
      {
        label: "移除音軌…",
        destructive: true,
        disabled: track.systemRole != null,
        run: removeTrack,
      },
      {
        label: "複製音軌",
        disabled: !trackDuplicateEnabled || track.systemRole != null,
        run: duplicateTrack,
      },
      { label: "上移", disabled: lanePeers[0]?.trackId === track.trackId, run: () => laneMove("up") },
      {
        label: "下移",
        disabled: lanePeers[lanePeers.length - 1]?.trackId === track.trackId,
        run: () => laneMove("down"),
      },
      { label: "移到最前", disabled: lanePeers[0]?.trackId === track.trackId, run: () => laneMove("first") },
      {
        label: "移到最後",
        disabled: lanePeers[lanePeers.length - 1]?.trackId === track.trackId,
        run: () => laneMove("last"),
      },
    ]);
  }
  function plugMove(slot: RackSlot, to: "first" | "last" | "up" | "down") {
    const chain = track.plugins;
    const i = chain.findIndex((s) => s.instanceId === slot.instanceId);
    if (i < 0) return;
    let ni = i;
    if (to === "first") ni = 0;
    else if (to === "last") ni = chain.length - 1;
    else if (to === "up") {
      if (i === 0) return;
      ni = i - 1;
    } else {
      if (i >= chain.length - 1) return;
      ni = i + 1;
    }
    if (ni === i) return;
    err = "";
    mq.run(mutKey.plugin(slot.instanceId), "move", () =>
      engineCommand("move_plugin", { instanceId: slot.instanceId, newIndex: ni }),
    );
  }
  function plugMenu(e: { clientX: number; clientY: number }, slot: RackSlot) {
    const currentSlot = () => track.plugins.find((s) => s.instanceId === slot.instanceId) ?? slot;
    const i = track.plugins.findIndex((s) => s.instanceId === slot.instanceId);
    openMenu(
      e.clientX,
      e.clientY,
      `Plugin「${slot.name}」操作`,
      pluginMenuItems({
        slot,
        index: i,
        chainLength: track.plugins.length,
        latencyEnabled,
        get monitorBypassShown() { return shownMonitorBypass(currentSlot()); },
        get monitorBypassPending() { return isMonitorBypassPending(monitorBypassState, slot.instanceId); },
        rename: { run: () => startRename(slot) },
        copy: pluginCopyEnabled ? { disabled: $pluginTransfer.busy,
          run: () => void runPluginTransfer(() => copyPlugin(slot.instanceId)) } : undefined,
        paste: pluginCopyEnabled ? { disabled: !$pluginTransfer.clipboard || $pluginTransfer.busy,
          run: () => pasteAt(slot.instanceId) } : undefined,
        run: {
          editor: () => void openEditor(slot),
          move: (to) => plugMove(slot, to),
          monitorBypass: () => monitorBypass(currentSlot()),
          remove: () => removePlugin(slot.instanceId),
        },
      }),
    );
  }
</script>

<svelte:window
  ondragend={() => { if ($pluginTransfer.drag) onPlugDragEnd(); }}
  ondrop={() => { if ($pluginTransfer.drag) onPlugDragEnd(); }}
/>

<div
  class="track-slot"
  in:fade={{ duration: introMs }}
  class:out={isOutput}
  class:drag-active={dragActive}
  class:dragging={dragging}
  class:unbound={needsRebind}
  style:transform={dragShift ? `translateX(${dragShift}px)` : undefined}
  draggable="true"
  data-track-id={track.trackId}
  data-console-kind={track.kind}
  role="listitem"
  aria-label="軌道 {track.name}"
  data-tooltip="拖曳排序；名稱改名、色塊換色；右鍵選單。"
  oncontextmenu={(e) => {
    if ((e.target as HTMLElement).closest("input, select, button, dialog")) return;
    e.preventDefault();
    trackMenu(e);
  }}
>
  <div class="strip">
  <div class="head">
    <span
    class="track-icon"
    role="img"
    aria-label={identityIcon.label}
    style:--icon-src={`url("${identityIcon.src}")`}
    style:--icon-color={cssColor(shownColor)}
    style:--icon-glow={`color-mix(in srgb, ${cssColor(shownColor)} 45%, transparent)`}
  ></span>
    {@render identityRail()}
    {#if track.systemRole}
      <!-- 系統輸出:每 session 恰各一,不可刪(engine 也擋);其餘軌一律由右鍵選單移除 -->
      <span
        class="sysbadge"
        data-tooltip="系統輸出軌；不可刪除。"
        >{track.systemRole === 'monitor' ? 'MON' : 'STR'}</span
      >
    {/if}
  </div>

  <div class="row source-row" data-tour="source">
    {#if track.kind === "audio"}
      <span class="lbl">來源</span>
      <!-- 樹狀來源選單:父層 ASIO / WASAPI(chev hover 放大,同 VST 插件選擇器) -->
      <SourcePicker
        trackId={track.trackId}
        trackName={track.name}
        value={sourceValue}
        inputNames={dev?.inputNames ?? []}
        maxIn={dev?.maxIn ?? 0}
        hasAsio={!!dev}
        {captureDevices}
        onOpen={loadCaptureDevices}
        onPick={setSource}
      />
    {:else if track.kind === "app"}
      <span class="lbl">來源</span>
      {#if needsRebind}
        <!-- P1-C:session 恢復後未綁定(engine 不猜 PID)→ 明確選擇程式 -->
        <span
          class="dim unboundtxt"
          data-tooltip={track.error ?? "請重選程序；引擎不會自動推測 PID。"}
          >未綁定程序</span
        >
        <button class="mini rebind" onclick={() => (pickerOpen = true)}
          >選擇程式…</button
        >
      {:else}
        <span
          class="boundname"
          data-tooltip={`捕捉 ${track.source?.name ?? "應用程式"}（PID ${track.source?.pid ?? 0}）。`}
          >{track.source?.name ?? `PID ${track.source?.pid}`}</span
        >
        <button
          class="mini"
          onclick={() => (pickerOpen = true)}
          data-tooltip="重選程序；僅列正在出聲的程式。"
          >更換</button
        >
        <button
          class="mini danger"
          onclick={clearApp}
          data-tooltip="解除綁定；軌道與插件保留。"
          >解除</button
        >
      {/if}
    {:else if track.kind === "fx"}
      <span
        class="source-fx"
        data-tooltip="FX 軌不擷取程式；路由上游軌至此。"
        >FX</span
      >
    {:else}
      <span class="lbl">裝置</span>
      <select
        value={track.output?.type === "asioOut"
          ? `asio:${track.output.channel}`
          : track.output?.type === "wasapi" && track.output.deviceId
            ? `wasapi:${track.output.deviceId}`
            : ""}
        onchange={(e) => setOutput(e.currentTarget.value)}
        onfocus={loadRenderDevices}
        aria-label="{track.name} 輸出裝置"
        data-tooltip={track.systemRole === "monitor"
          ? "監聽輸出 ASIO channel。"
          : "串流輸出 WASAPI 裝置（如 VB-CABLE）。"}
      >
        <option value="">(無)</option>
        {#if !dev}
          <optgroup label="系統">
            <option value="asio:0">主輸出(系統)</option>
          </optgroup>
        {/if}
        {#if dev}
          <optgroup label="ASIO">
            {#each pairOptions(dev.outputNames, "out") as o (o.value)}
              <option value={`asio:${o.value}`}>{o.label}</option>
            {/each}
          </optgroup>
        {/if}
        <optgroup label="WASAPI">
          {#each renderDevices as d (d.id)}
            <option value={`wasapi:${d.id}`}>{d.name}{d.default ? "（預設）" : ""}</option>
          {/each}
        </optgroup>
      </select>
    {/if}
  </div>

  <div class="row destination-row" data-tour="dest">
    <span class="lbl">送至</span>
    <DestinationSelect trackId={track.trackId} trackName={track.name}
      options={destCandidates(tracks, track.trackId)} selected={shownDests}
      pending={destsLocal !== null} onToggle={toggleDest}
      label="送至哪個音源"
      omitIds={sysOuts.map((t) => t.trackId)} />
  </div>

  {#snippet muteSwitch()}
    <button class="mini mute" class:on={track.mute} aria-pressed={track.mute}
      aria-label={track.mute ? `靜音中(點此取消)` : `靜音 ${track.name}`}
      onclick={() => setMute(!track.mute)}
      data-tooltip={track.mute ? "已靜音；點擊取消。" : "靜音此軌。"}>M</button>
  {/snippet}
  {#snippet rackSwitch()}
    <button class="mini mute rack-b" class:on={bypassLatched} disabled={rackPlugins.length === 0}
      aria-pressed={bypassLatched}
      aria-label={bypassLatched ? `恢復 ${track.name} bypass 前啟用的 plugin(目前全軌 bypass 中)` : `Bypass ${track.name} 全部 plugin`}
      onclick={bypassAll}
      data-tooltip={bypassLatched ? "全軌 bypass；點擊恢復。" : "全部插件 bypass（記憶啟用）；再按恢復。"}>B</button>
  {/snippet}
  <div class="row routing-row" data-tooltip={track.kind === "fx" ? "側鏈：只進插件 aux input，不進混音。" : undefined}>
    {#if sysOuts.length > 0}
      {#each sysOuts as sys (sys.trackId)}
        <label class="sys-dest">
          <input type="checkbox" checked={shownDests.includes(sys.trackId)}
            onchange={(e) => toggleDest(sys.trackId, e.currentTarget.checked)}
            aria-label="{track.name} 路由到{sysLabel(sys)}"
            data-tooltip="送往{sysLabel(sys)}輸出。" />
          <span class="sys-dot" style:background={matteColor(sys.color)} aria-hidden="true"></span>
          <span>{sys.systemRole === 'monitor' ? 'MON' : 'STR'}</span>
        </label>
      {/each}
      {#if track.kind === "app"}
        <label class="sys-dest">
          <input type="checkbox" class="follow-volume" checked={track.followSystemVolume ?? true}
            onchange={(e) => setFollowSystemVolume(e.currentTarget.checked)}
            aria-label="{track.name} 監聽跟隨 Windows 系統音量"
            data-tooltip="監聽乘上 Windows 主音量 × 此 app 音量（現在 {Math.round((track.systemVolumeGain ?? 1) * 100)}%）；串流與錄音不受影響。" />
          <span>跟隨音量</span>
        </label>
        {#if (track.followSystemVolume ?? true) && track.systemVolumeAvailable === false}
          <span class="follow-off"
            data-tooltip="讀不到系統音量（app session 未出現或 COM 失敗），目前以原始電平輸出。"
            >未跟隨</span
          >
        {/if}
      {/if}
    {:else if track.kind === "fx"}
      <span class="lbl">側鏈</span>
      <DestinationSelect trackId={track.trackId} trackName={track.name}
        options={sidechainCandidates(tracks)} selected={shownSidechain}
        pending={sidechainLocal !== null} onToggle={toggleSidechain}
        label="側鏈來源" panelSuffix="sidechain"
        emptyText="無側鏈來源輸入軌。" />
    {:else if isOutput && latencyEnabled}
      <!-- 勾選 = Low Latency(不加入 Compensation Delay);取消勾選 = Full PDC(對齊匯流分支) -->
      <label class="latency-toggle">
        <input
          type="checkbox"
          checked={shownLatencyPolicy() === "lowLatency"}
          disabled={isLatencyPolicyPending(latencyPolicyState)}
          onchange={(e) =>
            void setLatencyPolicy(e.currentTarget.checked ? "lowLatency" : "fullPdc")}
          aria-label="輸出軌 {track.name} 低延遲"
          data-tooltip="勾選＝Low Latency（不加補償）；取消＝Full PDC（sample-exact）。"
        />
        <span>低延遲</span>
      </label>
    {/if}
  </div>
  {#if appMonitorWarned}
    <p class="monitor-warn" role="note">
      來源 app 已在該裝置直接出聲，同時監聽會因延遲差產生梳狀濾波。
    </p>
  {/if}
  <!-- Processing Row:VST 展開/收合入口(整列可點;Routing 下方、Mute/Bypass 上方) -->
  <button
    type="button"
    class="row processing-row"
    class:open={vstOpen}
    aria-expanded={vstOpen}
    aria-label={vstOpen
      ? `收闔 ${track.name} 的 VST 面板`
      : `展開 ${track.name} 的 VST 面板(插件 ${track.plugins.length} 個)`}
    onclick={() => onVstToggle?.()}
    data-tooltip={vstOpen
      ? "收闔 VST 面板。"
      : "向右展開 VST 機架。"}
  >
    <span class="proc-icon" aria-hidden="true">
      <svg viewBox="0 0 16 16" width="12" height="12" focusable="false">
        <path d="M2.5 3.5h11v3.6h-11zM2.5 8.9h11v3.6h-11z" fill="none" stroke="currentColor" stroke-width="1.4" />
      </svg>
    </span>
    <span class="proc-label">VST</span>
    <span class="proc-count mono">{track.plugins.length}</span>
    <span class="proc-arrow" aria-hidden="true">▸</span>
  </button>
  <div class="lower">


  {#if pluginPickerOpen}
    <PluginPicker
      trackName={track.name}
      modules={scanModules}
      failures={scanFailed}
      {scanRunning}
      {scanProgress}
      {scanNotice}
      {onStartScan}
      {scanReady}
      onPick={addPlugin}
      {onCancelScan}
      onClose={() => { pluginPickerOpen = false; }}
    />
  {/if}

  <div class="fader">
    <div class="fctl">
      <div class="slotwrap">
        <input
          type="range"
          min="0"
          max="1.5"
          step="0.01"
          value={shownGain}
          aria-label="{track.name} 音量({Math.round(shownGain * 100)}%;滾輪微調,每格 2%;Ctrl+點擊 = 恢復 100%)"
          oninput={onGainInput}
          onchange={onGainChange}
          onclick={onGainClick}
          onwheel={onGainWheel}
          onpointerdown={onFaderDown}
          onpointermove={onFaderMove}
          onpointerup={onFaderUp}
          onpointercancel={onFaderUp}
          data-tour="fader"
          data-tooltip="音量 {Math.round(shownGain * 100)}%；滾輪微調，Ctrl+點擊 100%。"
        />
      </div>
    </div>
    <div class="meterwrap" data-tour="meter">
      {#if metered}
        <button type="button" class="meter-trigger" aria-disabled={!loudnessEnabled}
          aria-label={`開啟 ${track.name} 的響度分析`}
          aria-haspopup="dialog" aria-expanded={loudnessOpen} aria-controls={loudnessOpen ? "loudness-analysis" : undefined}
          data-tooltip={loudnessEnabled ? "響度分析；右鍵清除過載。" : "引擎不支援。"}
          onclick={(event) => { if (loudnessEnabled) onLoudnessOpen?.(track.trackId, event.currentTarget); }}>          
          <MeterCanvas strip={stripOfTrack(track.trackId, meterView)} />
        </button>
      {:else}
        <!-- P1-H:telemetry 預算外 = 錶不可用(非靜音);明確顯示狀態 -->
        <div
          class="nometer"
          data-tooltip="錶上限 64 軌；音訊不受影響。"
          ><span>無<br />錶</span></div
        >
      {/if}
      <button type="button" class="meter-more" disabled={!loudnessEnabled}
        aria-label={`${track.name} 的響度分析`}
        aria-haspopup="dialog" aria-expanded={loudnessOpen} aria-controls={loudnessOpen ? "loudness-analysis" : undefined}
        data-tooltip={loudnessEnabled ? "響度分析" : "引擎不支援。"}
        onclick={(event) => onLoudnessOpen?.(track.trackId, event.currentTarget)}>
        <span aria-hidden="true"><svg width="16" height="16" viewBox="0 0 16 16" fill="currentColor" focusable="false">
          <rect x="3" y="9" width="2" height="4" rx="0.5" />
          <rect x="7" y="3" width="2" height="10" rx="0.5" />
          <rect x="11" y="6" width="2" height="7" rx="0.5" />
        </svg></span>
      </button>
    </div>
    <!-- M/B 直欄:錶右側,B 上 M 下;置中排版下錶群組左移 -->
    <div class="console-switches">{@render rackSwitch()}{@render muteSwitch()}</div>
  </div>
  </div>

  {#snippet identityRail()}
  <!-- 名稱與色票共用標頭空間，保留原本的改名與換色操作。 -->
  <div class="colorbar" style:--track-accent={cssColor(shownColor)}>
    <input
      type="color"
      class="barpick"
      value={cssColor(shownColor)}
      data-tooltip="軌道識別色。"
      aria-label="軌道 {track.name} 的顏色"
      oninput={(e) => previewColor(e.currentTarget.value)}
      onchange={(e) => void commitColor(e.currentTarget.value)}
      oncancel={() => (dragColor = null)}
    />
    {#if editing}
      <input
        class="nameedit"
        bind:this={nameInput}
        bind:value={draft}
        draggable="false"
        aria-label="軌道名稱(Enter 套用、Esc 取消;不可空白)"
        onkeydown={(e) => {
          if (e.key === "Enter") commitName();
          else if (e.key === "Escape") editing = false;
        }}
        onblur={commitName}
        ondblclick={(e) => e.stopPropagation()}
      />
    {:else}
      <!-- P2-P:語意控制(非無語意 span);單擊/Enter 進入改名 -->
      <button
        class="name"
        data-tooltip="{track.name} — 點擊改名。"
        aria-label="軌道名稱:{track.name}(點擊改名)"
        onclick={startEdit}
        >{track.name}</button
      >
    {/if}
    <span class="console-gain mono">{Math.round(shownGain * 100)}%</span>
  </div>
  {/snippet}

  {#if err || track.error}
    <!-- P1-O:錯誤文字可選取複製;tooltip 帶完整原文 -->
    <p class="err mono" data-tooltip={`完整錯誤：\n${(err || track.error) ?? ""}`} role="alert">{err || track.error}</p>
  {/if}

  {#if pickerOpen}
    <AppPicker
      trackName={track.name}
      savedName={track.source?.name ?? null}
      onPick={pickApp}
      onClose={() => (pickerOpen = false)}
    />
  {/if}
  <ConfirmDialog confirm={confirmBox} onAnswer={answerConfirm} />

  {#if tip}
    <div class="gaintip mono" style="left:{tip.x + 14}px; top:{tip.y - 28}px"
      >{Math.round(tip.v * 100)}%</div
    >
  {/if}
  </div>

  <div class="vstside" class:open={vstOpen} inert={!vstOpen}>
    <div class="vstside-in">
  <!-- 標題列在機架盒子外(正上方);右鍵仍可開機架選單(button 已在 rackMenu 內過濾)。 -->
  <!-- svelte-ignore a11y_no_static_element_interactions -->
  <div class="vsthead" oncontextmenu={rackMenu}>
    <span class="vst-accent" style:--track-accent={cssColor(shownColor)} aria-hidden="true"></span>
    <span class="vsttitle">VST CHAIN</span>
    <span class="vstcount mono" aria-label="插件數量 {track.plugins.length}" data-tooltip="此軌 {track.plugins.length} 個插件。">{track.plugins.length}</span>
    {#if $pluginTransfer.busy || monitorBypassBusy}<span class="dim" role="status">處理中…</span>{/if}
    <span class="vsthead-actions">
      <button
        type="button"
        class="vsticonbtn vstadd"
        onclick={() => { pluginPickerOpen = true; }}
        aria-label="加入插件到 {track.name}"
        data-tour="plugin-add"
        data-tooltip="VST 清單；不自動掃描。"
      >
        <svg viewBox="0 0 16 16" width="14" height="14" aria-hidden="true" focusable="false">
          <path d="M8 3v10M3 8h10" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" fill="none" />
        </svg>
      </button>
      <button
        type="button"
        class="vsticonbtn vstclose"
        onclick={() => onVstToggle?.()}
        aria-label="收闔 {track.name} 的 VST 面板"
        data-tooltip="收闔 VST 面板。"
      >
        <svg viewBox="0 0 16 16" width="14" height="14" aria-hidden="true" focusable="false">
          <path d="M11.5 3l-5 5 5 5M6.5 3l-5 5 5 5" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" fill="none" />
        </svg>
      </button>
    </span>
  </div>
  {#snippet renameBox()}
    <!-- 插件自訂名稱行內編輯(Enter 套用、Esc 取消;空白 = 恢復原名) -->
    <input
      class="plugrename"
      bind:this={renameInput}
      bind:value={renameDraft}
      draggable="false"
      aria-label="插件名稱(Enter 套用、Esc 取消;空白 = 恢復原名)"
      onkeydown={(e) => {
        if (e.key === "Enter") commitRename();
        else if (e.key === "Escape") renamingId = null;
      }}
      onblur={commitRename}
      onclick={(e) => e.stopPropagation()}
      ondblclick={(e) => e.stopPropagation()}
      onpointerdown={(e) => e.stopPropagation()}
    />
  {/snippet}

  <!-- 機架是可聚焦的右鍵選單入口，保留 group 語意及內部控制項。 -->
  <!-- svelte-ignore a11y_no_noninteractive_tabindex, a11y_no_noninteractive_element_interactions -->
  <div class="vst" bind:this={vstBox}
    role="group" aria-label={`${track.name} 的 VST 機架`}
    tabindex={pluginCopyEnabled ? 0 : undefined}
    aria-busy={$pluginTransfer.busy || monitorBypassBusy}
    class:emptydrop={plugDropAt === 0 && track.plugins.length === 0}
    oncontextmenu={rackMenu} onkeydown={(e) => pluginMenuKey(e)}
    ondragover={onPlugDragOver} ondragleave={onPlugDragLeave} ondrop={onPlugDrop}>
    <div class="vstlist" role="list" aria-label={`${track.name} 的插件順序`}>
      {#each track.plugins as s, i (s.instanceId)}
        <!-- 可聚焦的插件選單入口，同時維持 listitem 語意。 -->
        <!-- svelte-ignore a11y_no_noninteractive_tabindex, a11y_no_noninteractive_element_interactions -->
        <div
          class="plug"
          class:placeholder={isPh(s)}
          draggable="true"
          class:dragging={plugDrag === s.instanceId}
          class:drag-active={plugDrag !== null}
          style:transform={`translateY(${plugShift(i)}px)`}
          role="listitem"
          tabindex="0"
          onkeydown={(e) => pluginMenuKey(e, s)}
          aria-label="plugin {s.name}"
          ondragstart={(e) => onPlugDragStart(e, s)}
          ondragend={() => { if ($pluginTransfer.drag) onPlugDragEnd(); }}
          oncontextmenu={(e) => {
            if ((e.target as HTMLElement).closest("button")) return;
            e.preventDefault();
            e.stopPropagation();
            plugMenu(e, s);
          }}
          data-tooltip={isPh(s) ? undefined : pluginCopyEnabled
            ? "拖曳排序；跨軌拖曳複製；右鍵選單。"
            : "拖曳排序；右鍵選單。"}
        >
          {#if isPh(s)}
            <!-- missing/broken/deferred:原鏈位保留,不參與 DSP;提供重試/重新定位/移除 -->
            <div class="plugtitle">
              <span class="phmark" data-tooltip={s.availability === "deferred"
                ? "Bypass 插件未載入（加快啟動）。"
                : `Plugin 載入失敗：${s.loadError ?? "原因未提供"}`}>{s.availability === "deferred" ? "⏸" : "⚠"}</span>
              <span
                class="plugname phname"
                data-tooltip={s.availability === "deferred"
                  ? `Plugin 檔案：\n${s.pluginPath}\n\nBypass 中，未載入。`
                  : `Plugin 檔案：\n${s.pluginPath}\n\n載入錯誤：${s.loadError ?? "原因未提供"}`}
              >
              <span class="phwhy">{phLabel(s)}</span>
              {#if renamingId === s.instanceId}
                {@render renameBox()}
              {:else}
                {s.name || basename(s.pluginPath)}
              {/if}
              {#if s.loadError}<span class="pherr">{s.loadError}</span>{/if}
              </span>
            </div>
            <div class="plugactions placeholder-actions">
              <button
                class="mini"
                onclick={() => retryPlugin(s)}
                data-tooltip={s.availability === "deferred"
                  ? "載入並恢復參數。"
                  : "以原路徑重載。"}
                >{s.availability === "deferred" ? "載入" : "重試"}</button
              >
              <button
                class="mini"
                onclick={() => relocatePlugin(s)}
                data-tooltip="指定替代檔案。"
                >定位</button
              >
            </div>
          {:else}
            {#if renamingId === s.instanceId}
              {@render renameBox()}
            {:else}
              <span
                class="plugname"
                role="button"
                tabindex="0"
                data-tooltip={s.displayName
                  ? `自訂名稱：${s.displayName}\n檔案：${s.pluginPath}`
                  : `${s.name} — 單擊開啟 plugin；右鍵選單。`}
                onclick={() => openEditor(s)}
                onkeydown={(e) => {
                  if (e.key === "Enter" || e.key === " ") {
                    e.preventDefault();
                    void openEditor(s);
                  }
                }}>{s.name}</span
              >
            {/if}
            <div class="plugactions">
              <button
                class="mini plugicon power"
                class:off={s.bypassed}
                aria-pressed={!s.bypassed}
                aria-label={s.bypassed ? `${s.name} bypass 中(點此啟用)` : `${s.name} 啟用中(點此 bypass)`}
                onclick={() => bypass(s)}
                data-tooltip={s.bypassed
                  ? "Bypass 中；點擊啟用。"
                  : "啟用中；點擊 bypass。"}
              >
                <img class="picon" src={s.bypassed ? powerOff : powerOn} alt="" draggable="false" />
              </button>
            </div>
          {/if}
          {#if latencyEnabled && shownMonitorBypass(s)}
            <span class="monitor-badge" role="img" aria-label="監聽略過（Monitor Bypass）已啟用"
              data-tooltip={isMonitorBypassPending(monitorBypassState, s.instanceId)
                ? "監聽略過：同步中。"
                : "低延遲略過此插件；右鍵取消。"}>MB</span>
          {/if}
        </div>
      {:else}
        <div class="empty-slot" class:drop-target={plugDropAt === 0}
          role="listitem" aria-live="polite">
          {plugDropAt === 0 ? "放開以複製插件" : "無插件"}
        </div>
      {/each}
    </div>
  </div>
    </div>
  </div>
</div>

<style>
  /* 槽 = 軌條 + (展開時)右側 VST sidecar;lane 幾何(laneView.ts)以此寬度構成 pitch */
  .track-slot {
    display: flex;
    flex: 0 0 auto;
    min-height: 0;
    align-items: stretch;
  }
  .track-slot.unbound .strip {
    opacity: 0.75;
  }
  /* VST sidecar:寬度含 8px 溝槽(SIDE_GAP),0↔SIDE_GAP+SIDE_W 過渡 →
   * 收闔時槽寬恰 = STRIP_W(虛擬化幾何不失準),右側軌道隨每幀 reflow 平滑讓位。
   * 收闔時 inert(不可聚焦/互動),visibility 延遲收尾避免內容先消失。 */
  .vstside {
    flex: 0 0 auto;
    width: 0;
    min-width: 0;
    overflow: hidden;
    visibility: hidden;
    display: flex;
    transition: width 0.18s ease, visibility 0s linear 0.18s;
  }
  .vstside.open {
    width: 176px; /* = SIDE_W(SIDE_GAP=0:與軌條緊貼整合成一張卡) */
    visibility: visible;
    transition: width 0.18s ease;
  }
  /* Sidecar = 同一張卡的右半:-1px 疊合軌條右框(單一 1px 分隔線),頂底隨槽拉伸,
   * 表面/邊框與 .strip 一致(整合 Channel Group,無獨立黑面板) */
  .vstside-in {
    margin-left: -1px; /* 疊合軌條右框:兩框合成一線 */
    width: 177px; /* border-box:含 1px 分隔框,可視寬 = SIDE_W */
    box-sizing: border-box;
    border: 1px solid var(--border);
    background: var(--bg-panel);
    display: flex;
    flex-direction: column;
    gap: 2px;
    min-height: 0;
  }
  .vsttitle {
    font-size: 11px;
    font-weight: 600;
    letter-spacing: 0.05em;
    color: var(--text);
    white-space: nowrap;
  }
  /* 小型 Channel Accent Indicator:呼沨軌條色,辨識處理區屬於哪條軌 */
  .vst-accent {
    flex: none;
    width: 3px;
    height: 14px;
    border-radius: 2px;
    background: var(--track-accent, var(--text-dim));
  }
  .vstcount {
    font-size: 11px;
    color: var(--text-dim);
  }
  .vstadd {
    flex: none;
  }
  .vstclose {
    flex: none;
  }
  /* 精簡工具列：右側 Add / Collapse 圖示鈕群（tooltip + hover + focus） */
  .vsthead-actions {
    margin-left: auto;
    display: flex;
    align-items: center;
    gap: 2px;
    flex: none;
  }
  .vsticonbtn {
    display: inline-flex;
    align-items: center;
    justify-content: center;
    width: 24px;
    height: 24px;
    min-width: 22px;
    min-height: 22px;
    padding: 0;
    background: transparent;
    border: 1px solid transparent;
    border-radius: 3px;
    color: var(--text-dim);
    line-height: 1;
  }
  .vsticonbtn:hover {
    color: var(--text);
    background: var(--bg-raised);
    border-color: var(--border);
  }
  .vsticonbtn:focus-visible {
    outline: 1px solid var(--accent);
    outline-offset: -1px;
  }
  /* Processing Row:整列可點的展開/收合入口(Routing 下方、Mute/Bypass 上方) */
  .processing-row {
    flex: 0 0 28px;
    min-height: 28px;
    display: flex;
    align-items: center;
    gap: 6px;
    padding: 0 8px;
    background: var(--bg);
    border: 1px solid var(--border);
    font: inherit;
    color: var(--text);
    cursor: pointer;
    user-select: none;
  }
  .processing-row:hover {
    background: var(--bg-raised);
  }
  .processing-row:focus-visible {
    outline: 2px solid var(--accent);
    outline-offset: -2px;
  }
  .proc-icon {
    display: inline-flex;
    align-items: center;
    flex: none;
    color: var(--text-dim);
  }
  .processing-row.open .proc-icon {
    color: var(--accent);
  }
  .proc-label {
    font-size: 11px;
    font-weight: 700;
    letter-spacing: 0.05em;
    color: var(--text-dim);
  }
  .processing-row.open .proc-label {
    color: var(--accent);
  }
  .proc-count {
    font-size: 11px;
    color: var(--text);
  }
  .proc-arrow {
    margin-left: auto;
    font-size: 10px;
    color: var(--text-dim);
    transition: transform 0.15s ease;
  }
  .processing-row.open .proc-arrow {
    transform: rotate(90deg);
    color: var(--accent);
  }
  .strip {
    background: var(--bg-panel);
    border: 1px solid var(--border);
    /* 直角音軌（去圓角；console 主題亦同） */
    padding: 8px 10px 0;
    display: flex;
    flex-direction: column;
    gap: 8px;
    flex: 0 0 176px;
    width: 176px;
    min-height: 0;
    overflow-y: auto;
    overflow-x: hidden; /* 軌內不出現橫向捲軸(內容過寬即截斷,不重疊撑不出) */
    user-select: none; /* 拖曳區禁選(全域已開放選取;錯誤文字 .err 例外) */
  }
  .strip .err {
    user-select: text;
  }
  .track-slot.dragging {
    /* 整卡已被拿起（軌條＋sidecar 同一張卡）：原地完全淨空 —— 半透明殘本
     * 會與跟隨的實體卡形成雙重殘影；排序去留由滑動預覽表達 */
    visibility: hidden;
  }
  /* .vstside.open 自帶 visibility:visible，會蓋過從 .dragging 繼承的 hidden，
   * 展開狀態拖曳時原地會殘留 VST 面板（語意錯誤：面板已跟著整卡拿起） */
  .track-slot.dragging .vstside {
    visibility: hidden;
  }
  /* 暫態落點:滑動預覽取代亮框染色 —— 拖曳中各卡以 transform 滑到放下後的排列。
   * transition 只在拖曳中(drag-active)開:放下時狀態與 transform 同一 flush 歸零,
   * 不套 transition、直接對齊最終排列(與預覽一致,零跳動)。
   * 功能性回饋:一律播放,不連動 OS 動畫設定(ADR 0007)。 */
  .track-slot.drag-active {
    transition: transform 0.16s ease;
  }
  .head {
    flex: 0 0 32px;
    display: flex;
    align-items: center;
    gap: 6px;
    min-width: 0;
    min-height: 32px;
  }
  /* 圖示線條跟隨音軌自訂色(mask 著色)，兩層低透明同色光暈做出淡淡螢光感。 */
  .track-icon {
    display: inline-block;
    width: 20px; height: 20px; padding: 0 4px; box-sizing: content-box; flex: none;
    background: var(--icon-color, #E2E5E8);
    -webkit-mask: var(--icon-src) center / contain no-repeat;
    mask: var(--icon-src) center / contain no-repeat;
    filter: drop-shadow(0 0 2px var(--icon-glow, transparent)) drop-shadow(0 0 5px var(--icon-glow, transparent));
  }
  .head > .sysbadge { flex: none; }
  .console-gain { flex: none; margin-left: auto; position: relative; pointer-events: none; font-size: 11px; }
  /* 名稱區 = 低飽和 Header Surface：軌道色只以淡色背景 + 圖示著色，
   * 不再以大片飽和色塊主導頂部（與 Meter/Clipping/Mute 狀態爭注意力）。 */
  .colorbar {
    position: relative;
    height: 32px;
    flex: 1;
    min-width: 0;
    border-radius: 3px;
    padding: 0 6px 0 9px;
    display: flex;
    align-items: center;
    gap: 6px;
    background: color-mix(in srgb, var(--track-accent, #8a8f94) 12%, var(--channel-surface, var(--bg-panel)));
    justify-content: flex-start;
  }
  /* 透明滿版色票:點色塊任何位置(名稱以外)都開原生調色盤 */
  .barpick {
    position: absolute;
    inset: 0;
    width: 100%;
    height: 100%;
    padding: 0;
    border: 0;
    background: none;
    opacity: 0;
    cursor: pointer;
  }
  .barpick:focus-visible {
    outline: 2px solid var(--accent);
    outline-offset: -2px;
  }
  .name {
    /* P2-P:改名入口改為 button(語意控制);藥丸外觀與色條點擊區明顯區分 */
    position: relative;
    z-index: 1;
    background: rgb(0 0 0 / 0.35);
    border: 1px solid rgb(255 255 255 / 0.18);
    border-radius: 11px;
    padding: 1px 12px;
    font: inherit;
    font-size: 13px;
    font-weight: 600;
    color: var(--text);
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
    max-width: 100%;
    min-width: 0;
    cursor: pointer;
  }
  .name:hover {
    background: rgb(0 0 0 / 0.55);
    border-color: rgb(255 255 255 / 0.35);
    color: white;
  }
  .nameedit {
    position: relative;
    z-index: 1;
    font-size: 13px;
    font-weight: 600;
    min-width: 0;
    max-width: 100%;
    flex: 1;
    padding: 1px 4px;
    text-align: center;
    border: 1px solid var(--accent);
    border-radius: 4px;
    background: rgb(0 0 0 / 0.35);
  }
  .row {
    /* 各類音軌共用 Audio 軌的列高，讓下方推桿與機架起點一致。 */
    flex: 0 0 24px;
    min-height: 24px;
    display: flex;
    align-items: center;
    gap: 6px;
    min-width: 0;
  }
  .routing-row {
    flex-basis: 32px;
    min-height: 32px;
  }
  .row select {
    flex: 1;
    min-width: 0;
    padding: 3px 6px;
    font-size: 12px;
  }
  .lbl {
    color: var(--text-dim);
    font-size: 12px;
    flex-shrink: 0;
  }
  /* 系統輸出快速勾選(輸入軌):與 destination-trigger 同高度的小 chip */
  .sys-dest {
    display: flex; align-items: center; gap: 5px; min-width: 0;
    padding: 3px 6px; font-size: 12px; line-height: normal; cursor: pointer;
    background: var(--bg); color: var(--text); border: 1px solid var(--border);
    border-radius: var(--flat-radius);
  }
  .sys-dest:hover { background: var(--bg-raised); }
  .follow-off { color: var(--text-dim); font-size: 11px; white-space: nowrap; }
  .sys-dest input { flex: none; margin: 0; width: 14px; height: 14px; accent-color: var(--accent); }
  .sys-dot { width: 7px; height: 7px; border-radius: 50%; flex: none; }
  /* 低延遲勾選框(輸出軌):勾 = Low Latency,不勾 = Full PDC */
  .latency-toggle {
    display: flex; align-items: center; gap: 5px; min-width: 0;
    font-size: 12px; line-height: normal; cursor: pointer; user-select: none;
  }
  .latency-toggle input { flex: none; margin: 0; width: 14px; height: 14px; accent-color: var(--accent); }
  /* VST 常駐 box:sidecar 內滿高,內容超出即內捲 */
  .vst {
    flex: 1 1 auto;
    min-height: 72px;
    display: flex;
    flex-direction: column;
    font-size: 12px;
    background: var(--bg);
    border: 1px solid var(--border);
    border-radius: 6px;
    overflow: hidden;
  }
  /* 標題列已移到盒子外:不再需要盒內頭部的底色/分隔線 */
  .vstlist {
    flex: 1 1 auto;
    min-height: 0;
    overflow-y: auto;
    padding: 4px;
    display: flex;
    flex-direction: column;
    gap: 2px;
  }
  .vsthead {
    flex: none;
    display: flex;
    align-items: center;
    gap: 6px;
    padding: 0 1px 2px;
    color: var(--text-dim);
    user-select: none;
  }
  .plug {
    display: flex;
    flex-direction: column;
    align-items: stretch;
    gap: 1px;
    padding: 3px 4px;
    background: var(--bg-raised);
    border: 1px solid var(--border);
    border-radius: 6px;
  }
  .plugtitle {
    display: flex;
    align-items: flex-start;
    min-width: 0;
  }
  .plugactions {
    display: flex;
    align-items: center;
    gap: 4px;
    height: 22px;
    line-height: 1;
  }
  .placeholder-actions {
    height: auto;
    min-height: 22px;
  }
  /* placeholder(missing/broken):整列黯淡、警示色標記,功能按鈕照常 */
  .plug.placeholder {
    opacity: 0.55;
    background: color-mix(in srgb, var(--warn) 8%, transparent);
    border-left: 2px solid var(--warn);
  }
  .phmark {
    color: var(--warn);
    flex-shrink: 0;
    font-size: 11px;
  }
  .phname {
    display: flex;
    flex-direction: column;
    gap: 0;
  }
  .phwhy {
    color: var(--warn);
    font-size: 10px;
    font-weight: 700;
  }
  .pherr {
    color: var(--text-dim);
    font-size: 10px;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .sysbadge {
    font-size: 10px;
    color: var(--text-dim);
    border: 1px dashed var(--border);
    border-radius: 4px;
    padding: 0 5px;
    flex-shrink: 0;
  }
  .plug.dragging {
    opacity: 0.35;
  }
  .vst.emptydrop {
    /* 主題的面板陰影不可蓋過有效落點。 */
    box-shadow: inset 0 0 0 2px var(--accent) !important;
  }
  .empty-slot {
    display: flex;
    align-items: center;
    justify-content: center;
    min-height: 32px;
    padding: 4px 6px;
    border: 2px dashed transparent;
    border-radius: 4px;
    color: var(--text-dim);
    pointer-events: none;
  }
  .empty-slot.drop-target {
    border-color: var(--accent);
    background: color-mix(in srgb, var(--accent) 14%, transparent);
    color: var(--text);
  }
  /* motion.css 的 #app :is(…, .plug, …) 以 ID 優先序整組蓋掉 transition,
   * 滑動預覽的 transform 轉場失效(列瞬跳,不如音軌流暢);用同級 #app
   * 選擇器搶回來,時長/曲線與音軌 .strip.drag-active 完全一致 */
  :global(#app) .plug.drag-active {
    transition: transform 0.16s ease;
  }
  .power {
    display: inline-flex;
    align-items: center;
    justify-content: center;
  }
  .plug .mini.plugicon {
    width: 22px;
    min-width: 22px;
    height: 22px;
    min-height: 22px;
    padding: 0;
    background: transparent;
    border: 0;
    border-radius: 0;
  }
  .plug .mini.plugicon:hover {
    opacity: 0.75;
  }
  .plug .mini.plugicon:focus-visible {
    outline: 1px solid var(--accent);
    outline-offset: -1px;
  }
  .picon {
    width: 12px;
    height: 12px;
    pointer-events: none;
  }
  .plugname {
    color: var(--text);
    width: 100%;
    padding: 0 2px;
    cursor: default;
    font-size: 12px;
    line-height: 18px;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
    min-width: 0;
  }
  .plugname:hover {
    color: var(--accent);
  }
  .plug:not(.placeholder) .plugname {
    cursor: pointer;
  }
  /* P1-C:needsRebind 黯淡提示(軌道保留、安全靜音) */
  .unboundtxt {
    font-size: 12px;
    flex: 1;
    min-width: 0;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .boundname {
    font-size: 12px;
    flex: 1;
    min-width: 0;
    white-space: nowrap;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .rebind {
    border-color: var(--warn);
    color: var(--warn);
  }
  /* P1-H:telemetry 預算外的「無錶」狀態(非靜音) */
  .nometer {
    flex: 1;
    display: flex;
    align-items: center;
    justify-content: center;
    background: repeating-linear-gradient(
      45deg,
      var(--bg) 0 6px,
      var(--bg-raised) 6px 12px
    );
    border: 1px solid var(--border);
    border-radius: 4px;
    color: var(--text-dim);
    font-size: 10px;
    text-align: center;
    line-height: 1.3;
    user-select: none;
  }
  .mini {
    padding: 1px 6px;
    font-size: 11px;
    line-height: 1.4;
  }
  .mute {
    min-width: 30px;
    min-height: 26px;
  }
  .power.off {
    color: var(--text-dim);
    opacity: 0.6;
  }
  .power:not(.off) {
    color: var(--ok);
  }
  .mute.on {
    background: var(--warn);
    border-color: var(--warn);
    color: #14161a;
    font-weight: 700;
  }
  .danger:hover {
    color: var(--err);
  }
  /* 下段 = fader + 錶(VST 機架在右側 sidecar);置中 */
  .lower {
    flex: 1;
    min-height: 0;
    display: flex;
    justify-content: center;
    gap: 8px;
  }
  /* 垂直 fader(窄)+ 垂直錶;M / 推桿 / % 同一欄直排 */
  .fader {
    flex: 0 0 auto;
    min-height: 0;
    display: flex;
    align-items: stretch;
    gap: 6px;
  }
  .fctl {
    display: flex;
    flex-direction: column;
    align-items: center;
    gap: 6px;
    min-height: 0;
    /* 讓推桿與錶同高：下方讓位給 meter-more(44px)的高度，拉桿底 = 音頻錶底 */
    padding-bottom: 44px;
  }
  /* 推桿槽 + 刻度:硬體 channel strip 型。槽寬 = 12 = cap 寬,cap 恰好填滿溝槽不外伸 */
  .slotwrap {
    position: relative;
    flex: 1;
    min-height: 0;
    width: 12px;
    display: flex;
  }
  .slotwrap::before {
    /* 刻度尺(左側,12 格):對齊 Chromium 實測 thumb 中心行程
       (邊緣鉗制移動:center(f) = 18.5px + f·(H−36px),H = 槽高;
       縮 1px 底邊讓第 12 格刻度不被裁掉) */
    content: "";
    position: absolute;
    left: -4px;
    top: 17.5px;
    bottom: 17.5px;
    width: 4px;
    background: repeating-linear-gradient(
      180deg,
      var(--border) 0 1px,
      transparent 1px calc(100% / 12)
    );
  }
  .slotwrap::after {
    /* 100%(unity)定位記號:值域 0–150%,對齊實測 thumb 中心行程
       center(f) = 18.5px + f·(H−36px),f = 值/1.5;1.0 → 2/3 處,−1px 置中 2px 記號 */
    content: "";
    position: absolute;
    left: -6px;
    bottom: calc(18.5px + (100% - 36px) * 2 / 3 - 1px);
    width: 6px;
    height: 2px;
    background: var(--accent);
    opacity: 0.75;
  }
  .slotwrap input[type="range"] {
    -webkit-appearance: none;
    appearance: none;
    writing-mode: vertical-lr;
    direction: rtl; /* min 下、max 上;WebView2(Chromium ≥123)原生支援 */
    width: 12px;
    min-width: 12px;
    flex: none; /* row 主軸 = 寬度;勿用 flex:1 撐寬,否則槽比 cap 寬 */
    /* 長度加倍(下限 160→320):空間不足時 strip 改內捲,滑鼠拉取行程保證加倍 */
    min-height: 320px;
    background: transparent;
    padding: 0;
  }
  /* 硬體推桿:槽 = 內凹深色溝槽 */
  .slotwrap input[type="range"]::-webkit-slider-runnable-track {
    width: 100%;
    border-radius: 5px;
    background: linear-gradient(90deg, #04060a, #12151b 50%, #04060a);
    border: 1px solid #05070a;
    box-shadow:
      inset 0 2px 5px rgb(0 0 0 / 0.85),
      inset 0 -1px 3px rgb(0 0 0 / 0.6);
  }
  /* 硬體推桿 cap:金屬體 + 橫紋 + accent 中心線;與槽同寬置中,不外伸不偏移 */
  .slotwrap input[type="range"]::-webkit-slider-thumb {
    -webkit-appearance: none;
    width: 12px;
    height: 30px;
    border-radius: 3px;
    border: 1px solid #5b6470;
    background:
      linear-gradient(
        180deg,
        transparent calc(50% - 1px),
        var(--accent) calc(50% - 1px) calc(50% + 1px),
        transparent calc(50% + 1px)
      ),
      repeating-linear-gradient(180deg, rgb(255 255 255 / 0.07) 0 1px, transparent 1px 4px),
      linear-gradient(180deg, #3a424b, #262b32 45%, #171a1f);
    box-shadow:
      0 2px 6px rgb(0 0 0 / 0.7),
      inset 0 1px 0 rgb(255 255 255 / 0.15),
      inset 0 -2px 3px rgb(0 0 0 / 0.55);
    margin-left: -1px; /* 同原版對齊公式:抵銷 track border,與槽量齊 */
  }
  .meterwrap {
    flex: 0 0 40px;
    min-height: 0;
    display: flex;
    flex-direction: column;
  }
  .meter-trigger {
    display: block; flex: 1; min-height: 0; width: 40px;
    padding: 0; border: 0; border-radius: 0; background: transparent;
  }
  .meter-trigger[aria-disabled="true"] { cursor: default; }
  .meter-more {
    flex: 0 0 44px; width: 40px; min-height: 44px; padding: 0;
    display: flex; align-items: center; justify-content: flex-start;
    border: 0; background: transparent;
  }
  .meter-more > span {
    /* 排除 MeterCanvas 右側 24px 刻度，圖示對齊雙聲道電平條，點擊範圍不縮小。 */
    width: calc(100% - 24px); height: 24px; display: grid; place-items: center;
    color: var(--text-dim);
    transition: color var(--motion-dur-1) var(--motion-ease-standard), background-color var(--motion-dur-1) var(--motion-ease-standard);
  }
  .meter-more:hover:not(:disabled) > span, .meter-more[aria-expanded="true"] > span {
    color: var(--text); background: var(--bg-raised);
  }
  .meterwrap .nometer { flex: 1; }
  .dim {
    color: var(--text-dim);
    font-size: 11px;
  }
  .mono {
    font-family: var(--mono);
  }
  .err {
    color: var(--err);
    font-size: 11px;
    margin: 0;
    padding-bottom: 6px;
  }
  .monitor-warn {
    color: var(--text-dim);
    font-size: 11px;
    line-height: 1.4;
    margin: 0;
    padding: 0 2px 6px;
  }
  .gaintip {
    position: fixed;
    z-index: 100;
    background: var(--bg-raised);
    border: 1px solid var(--accent);
    color: var(--text);
    font-size: 12px;
    line-height: 1.4;
    padding: 2px 7px;
    border-radius: 4px;
    pointer-events: none;
    box-shadow: 0 2px 10px rgb(0 0 0 / 0.5);
  }
</style>
