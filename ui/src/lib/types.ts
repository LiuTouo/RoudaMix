// DTO 鏡像 — 契約權威:contracts/protocol.schema.json $defs(protocol v2 / telemetry v4)

export interface ConnectionStatus {
  connected: boolean;
  epoch: number;
  engineVersion: string;
  /** P1-L 細分:connecting | spawning | connected | spawn_failed | disconnected */
  phase?: string;
  /** phase 詳情(spawn 失敗原因等;空 = 無) */
  detail?: string;
  /** engine 換代計數(bridge 每次 spawn 成功 +1);用於偵測 engine 重生 */
  bootGen?: number;
}

export interface ParamValue {
  paramId: number;
  normalized: number;
}

export interface TrackSource {
  type: "sine" | "asioIn" | "app" | "wasapiIn";
  freq?: number; // sine
  channel?: number; // asioIn(pair 基底)
  mono?: boolean; // asioIn:單聲道來源(channel 複製到 L/R)
  pid?: number; // app(M5b)
  name?: string; // app 顯示名
  deviceId?: string; // wasapiIn(M6;空 = 預設麥克風)
}

export interface TrackOutput {
  type: "asioOut" | "wasapi";
  channel?: number; // asioOut(pair 基底)
  deviceId?: string; // wasapi(M5c)
}

export interface AudioApp {
  pid: number;
  name: string;
  path?: string | null; // P1-C:exe 完整路徑(同名程序辨識)
}

export interface RenderDevice {
  id: string;
  name: string;
  default: boolean;
  sampleRate: number;
}

export interface CaptureDevice {
  id: string;
  name: string;
  default: boolean;
  sampleRate: number;
}

export interface Track {
  trackId: number;
  kind: "audio" | "app" | "fx" | "output";
  systemRole?: "monitor" | "stream" | null; // 系統輸出(不可刪;每 session 恰好各一)
  latencyPolicy?: "fullPdc" | "lowLatency";
  name: string;
  color: number; // 0xRRGGBB
  source: TrackSource | null;
  dests: number[];
  /** 側鏈來源軌 id 清單(僅 fx 軌使用;訊號進 plugin aux input,不進混音) */
  sidechain?: number[];
  output: TrackOutput | null;
  gain: number; // 線性 [0,4]
  mute: boolean;
  /** app capture 監聽路徑乘上系統音量（Windows 主音量 × 該 app session） */
  followSystemVolume?: boolean;
  /** 現行跟隨增益（engine 實測值;1 = 未跟隨或原始電平） */
  systemVolumeGain?: number;
  /** null = 尚未擷取（engine 未跑）/ 未啟動 capture */
  systemVolumeAvailable?: boolean | null;
  plugins: RackSlot[];
  /** P1-H:telemetry strip 預算內有錶(false = 錶不可用,非靜音) */
  metered?: boolean;
  error?: string | null; // 軌道級錯誤(capture 失效等)
}

export interface TelemetryStripIdentity {
  id: number;
  /** Engine 發布的 SHM-compatible classifier；client 只比較，不宣告數值語意。 */
  kind: number;
  trackId: number | null;
  instanceId: number | null;
}

export interface EngineStatus {
  running: boolean;
  deviceKey: string | null;
  sampleRate: number;
  bufferSize: number | null;
  inputLatency: number | null;
  outputLatency: number | null;
  xruns: number;
  trackCount: number;
  pluginFails: number;
  revision?: number; // 權威 dirty 版號(所有成功 mutation +1,含 set_param)
  latencyGeneration?: number;
  pluginDelay?: { monitorSamples: number | null; streamSamples: number | null };
  telemetryStrips: TelemetryStripIdentity[];
  tracks: Track[];
  error: string | null;
}

export interface RackSlot {
  instanceId: number;
  name: string;
  /** 使用者自訂名稱(engine 已解析進 name);null = 未自訂,僅供 tooltip 標示 */
  displayName?: string | null;
  pluginPath: string;
  classId: string;
  bypassed: boolean;
  monitorBypassed?: boolean;
  latencySamples?: number | null;
  effectiveLatencySamples?: number | null;
  monitorLatencySamples?: number | null;
  runtimeState?: "active" | "preparing" | "degraded" | "suspended";
  monitorState?: "active" | "preparing" | "degraded" | "suspended";
  params: ParamValue[];
  availability?: "ok" | "missing" | "loadFailed" | "deferred"; // != ok = placeholder(不參與 DSP);deferred = bypass 中未載入(非錯誤)
  loadError?: string | null;
}

/** load_session reply 的 structured diagnostics(engine 端載不動的 plugin) */
export interface MissingPlugin {
  trackId: number; // 檔案內舊 id
  trackName: string;
  index: number;
  name: string;
  pluginPath: string;
  classId: string;
  code: string;
  message: string;
}

export interface ScanModule {
  path: string;
  classes: PluginClass[];
}

export interface ScanFailure {
  path: string;
  error: string;
}

export interface ParamInfo {
  paramId: number;
  name: string;
  normalized: number;
  default: number;
  bypass: boolean;
}

export interface PluginClass {
  uid: string;
  name: string;
  vendor: string;
  version: string;
  subcategories: string;
}

export interface Snapshot {
  epoch: number;
  engineVersion: string;
  status: EngineStatus;
  tracks: Track[];
  telemetryStrips: TelemetryStripIdentity[];
  lastScan: ScanModule[] | null;
  capabilities?: string[];
}

export interface LatencyReportOutput {
  trackId: number;
  totalPluginDelaySamples: number;
  compensationDelaySamples: number;
  synchronized: boolean;
}

export interface LatencyReportEdge {
  fromTrackId: number;
  toTrackId: number;
  compensationDelaySamples: number;
}

export interface LatencyReport {
  generation: number;
  ok: boolean;
  error: string;
  bufferBytes: number;
  outputs: LatencyReportOutput[];
  edges: LatencyReportEdge[];
  tracks: Track[];
}

export interface DeviceInfo {
  deviceKey: string;
  name: string;
  maxIn: number;
  maxOut: number;
  sampleRates: number[];
  currentSampleRate: number; // driver 現行率(硬體面板才是權威)
  minBufferSize: number;
  maxBufferSize: number;
  preferredBufferSize: number;
  bufferSizes: number[]; // driver granularity 展開(空 = UI 自行過濾)
  inputNames: string[]; // per-channel 名稱(UI 下拉)
  outputNames: string[];
}

// telemetry SHM(contracts/telemetry_abi.md v4)
export interface MeterStrip {
  /** SHM 原始身分欄位；消費端不得解讀，對應以 Snapshot.telemetryStrips 為準。 */
  instanceId: number;
  kind: number;
  peakL: number;
  peakR: number;
  rmsL: number;
  rmsR: number;
}

export interface MetersFrame {
  sequence: number;
  xruns: number;
  /** P1-J:audio callback CPU 佔比(RT 端 TSC 量測;>1 = 過載) */
  callbackLoad?: number;
  sampleRate: number;
  bufferSize: number;
  inputLatency: number;
  outputLatency: number;
  strips: MeterStrip[];
  pluginLoads?: Array<{
    instanceId: number;
    variant: 0 | 1;
    processLoad: number;
  }>;
  spectrum: number[] | null; // 線性 0..Nyquist,dB(-120 floor);null = 無頻譜
}
