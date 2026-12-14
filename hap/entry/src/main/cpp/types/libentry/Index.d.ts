export interface RuntimeStatus {
  running: boolean;
  paused: boolean;
  connected: boolean;
  wmAgentReady: boolean;
  gmsAvailable?: boolean;
  microgAvailable?: boolean;
  gmsEnabled?: boolean;
  gmsMode?: string;
  vsyncActive: boolean;
  inputReady: boolean;
  audioActive: boolean;
  frames: number;
  width: number;
  height: number;
  displayRotation?: number;
  fps: number;
  refreshRate: number;
  cpuPercent: number;
  memMb: number;
  hostMemMb?: number;
  gfxMemMb?: number;
  memLimitMb: number;
  activeProcs: number;
  hostCpuCores?: number;
  profile: string;
  gpuMode: string;
  syscallMode: string;
  arm32TranslatorMode?: string;
  arm32TranslatorActive?: string;
  gpuRenderer: string;
  executionMode?: string; // 'native' | 'hybrid_jit'
  executionTier?: string; // 'tier1_native' | 'tier1s_signed_hsp' | 'hybrid_jit' | 'tier2_wasm_jit' | 'tier3_zero_jit'
  executionTierLabel?: string;
  executionTierDetail?: string;
  fortAvailable?: boolean;
  shieldLocked?: boolean;
  cpuset: string;
  topology: string;
  statusText: string;
  activeInstanceId: string;
  shareDir: string;
}

export interface DisplayStats {
  displaySlot: number;
  attached: number;
  visible: number;
  width: number;
  height: number;
  framesPosted: number;
  fps: number;
  topBarColor: number;
}

export interface ImeState {
  seq: number;
  active: boolean;
  slot: number;
  inputType: number;
  imeOptions: number;
  showView: number;
  cursorSeq: number;
  cursorSlot: number;
  cursorX: number;
  cursorY: number;
  cursorH: number;
  lastTapX: number;
  lastTapY: number;
  pkg: string;
}

export const startContainer: (
  sandboxTempDir: string,
  svboxPath: string,
  androidDir: string,
  mode: string,
  width: number,
  height: number
) => string;

export const attachHwcSocket: (sockPath: string, width: number, height: number) => string;
export const stopContainer: () => string;
export const stopContainerAsync: () => Promise<string>;
export const fastKillContainer: () => void;
export const reapOrphans: (filesDir?: string) => number;
export const sendNavKey: (key: string) => boolean;
export const sendScroll: (x: number, y: number, deltaY: number) => boolean;
export const sendDisplayScroll: (slot: number, x: number, y: number, deltaY: number) => boolean;
export const setResourceConfig: (
  profile: string,
  cpuset: string,
  memMb: number,
  diskLimitGb?: number,
  cpuCores?: number
) => boolean;
export const setInstanceConfig: (
  instanceId: string,
  dataSubdir: string,
  dpi: number,
  enableAudio: boolean,
  enableRoot: boolean,
  brand: string,
  model: string,
  adbPort: number,
  enableGms?: boolean,
  gmsMode?: string,
  baseImageId?: string,
  useSharedApps?: boolean
) => boolean;
export const getActiveInstanceId: () => string;
export const getInstanceDiskMb: (filesDir: string, dataSubdir: string) => number;
export const getInstanceDiskMbAsync: (filesDir: string, dataSubdir: string) => Promise<number>;
export const cleanInstanceCache: (filesDir: string, dataSubdir: string) => number;
export const cleanInstanceCacheAsync: (filesDir: string, dataSubdir: string) => Promise<number>;
export const cloneInstanceAsync: (filesDir: string, srcSubdir: string, dstSubdir: string) => Promise<boolean>;
export const deleteInstanceData: (filesDir: string, dataSubdir: string) => boolean;
export const backupInstanceAsync: (
  filesDir: string,
  dataSubdir: string,
  outTarPath: string,
  compress: boolean
) => Promise<string>;
export const restoreInstanceAsync: (
  filesDir: string,
  dataSubdir: string,
  inTarPath: string
) => Promise<string>;
export const listBackupFiles: (backupDir: string) => string[];
export const listGsfBackupFiles: (backupDir: string) => string[];
export const exportGsfIdentityAsync: (filesDir: string, dataSubdir: string, outTarPath: string) => Promise<string>;
export const importGsfIdentityAsync: (filesDir: string, dataSubdir: string, inTarPath: string) => Promise<string>;
export const getPathSizeMbAsync: (targetPath: string) => Promise<number>;
export const deleteManagedPathAsync: (targetPath: string) => Promise<boolean>;
export const assembleGmsLayerAsync: (stagingDir: string, outDir: string) => Promise<string>;
export const extractZip64Async: (zipPath: string, outDir: string) => Promise<string>;
export const extractTarGzAsync: (tarGzPath: string, outDir: string) => Promise<string>;
export const ensureDir: (path: string) => boolean;
export interface Arm32TranslatorInfo {
  installed: boolean;
  kind: string;       // 'tango' | 'exagear' | 'qemu'
  name: string;       // 'tango_translator' | 'ubt_a32a64' | 'qemu-arm'
  version: string;
  license: string;
  path: string;
  sizeBytes: number;
  sha256Short: string;
  builtinQemuReady: boolean;
}

export const setGpuMode: (gpuMode: string) => boolean;
export const setSyscallMode: (syscallMode: string) => boolean;
export const setArm32TranslatorMode: (mode: string) => boolean;
export const setExecutionMode: (mode: string) => boolean;
export const getExecutionMode: () => string;
export const getHybridJitStats: () => string;
export const sendAotControlCommand: (cmd: string) => string;
export const getArm32TranslatorInfo: (filesDir: string) => Arm32TranslatorInfo;
export const installArm32TranslatorAsync: (
  filesDir: string,
  srcPath: string,
  preferredName?: string
) => Promise<string>;
export const removeArm32TranslatorAsync: (filesDir: string) => Promise<string>;
export const decompressXzAsync: (input: ArrayBuffer) => Promise<ArrayBuffer>;
export const setRefreshRate: (hz: number) => boolean;
export const setDisplayRefreshRate: (slot: number, hz: number) => boolean;
export const setPaused: (paused: boolean) => string;
export const trimMemory: () => string;
export const setVisible: (visible: boolean) => boolean;
export const setDisplayVisible: (slot: number, visible: boolean) => boolean;
export const saveRawSnapshot: (path: string, width: number, height: number, pixels: ArrayBuffer) => boolean;
export const runGuestCmd: (cmd: string, outPath: string) => boolean;
export const installLocalApkAsync: (guestApkPath: string) => Promise<string>;
export const getGsfAndroidId: (filesDir?: string, dataSubdir?: string) => string;
export const resetGmsPlayCacheAsync: () => Promise<string>;
export const dumpProcs: (outPath: string) => boolean;
export const injectTap: (x: number, y: number) => boolean;
export const injectNormTouch: (slot: number, fingerId: number, action: number, nx: number, ny: number) => boolean;
export const setKeymapConfig: (slot: number, enabled: boolean, rulesSpec: string) => boolean;
export const isWmAgentReady: () => boolean;
export const getIconsDir: () => string;
export const wmRpc: (cmd: string) => string;
export const wmRpcAsync: (cmd: string) => Promise<string>;
export const allocDisplaySlot: (pkg: string) => number;
export const findDisplaySlot: (pkg: string) => number;
export const releaseDisplaySlot: (slot: number) => boolean;
export const pollWmEvents: () => string;
export const getDisplayStats: (slot: number) => DisplayStats;
export const getImeState: () => ImeState;
export const setHostImeActive: (slot: number, active: boolean) => boolean;
export const setDisplay0Rotation: (rotation: number) => boolean;
export const notifyWindowActive: (slot: number, active: boolean) => boolean;
export const setCtrlVHandler: (slot: number, cb: (slot: number) => void) => boolean;
export const clearCtrlVHandler: (slot: number) => boolean;
export interface HostCapabilityInfo {
  totalCores: number;
  bigCores: number;
  mediumCores: number;
  littleCores: number;
  maxGuestCores: number;
  memTotalMb: number;
  memAvailableMb: number;
  safeMemBudgetMb: number;
  maxSingleInstanceMemMb: number;
  freeDiskMb: number;
  vulkanSupported: boolean;
  allowNativeResolution: boolean;
  perfTier: string; // 'entry' | 'standard' | 'high' | 'flagship'
  executionMode?: string;
  executionTier?: string;
  executionTierLabel?: string;
  executionTierDetail?: string;
  wasmCacheEnabled?: boolean;
  tier1HwAvailable?: boolean;
  wcmAvailable?: boolean;
  tier2HwAvailable?: boolean;
  phoneTargetBuild?: boolean;
}

export const getHostCapability: (filesDir?: string) => HostCapabilityInfo;
export const getStatus: (includeTelemetry?: boolean) => RuntimeStatus;
export const listRunningInstances: (sandboxTempDir: string) => string;
export const sendInstanceCtrlAsync: (
  sandboxTempDir: string,
  instanceId: string,
  cmd: string,
  timeoutMs?: number
) => Promise<string>;
export const isStopRequestedByCtrl: () => boolean;
export const addSharedAppAsync: (filesDir: string, srcPath: string, hintLabel?: string) => Promise<string>;
export const shareInstanceAppAsync: (
  filesDir: string,
  dataSubdir: string,
  pkg: string,
  hintLabel?: string
) => Promise<string>;
export const removeSharedApp: (filesDir: string, pkg: string) => string;
export const listSharedApps: (filesDir: string) => string;
export const listInstanceUserApps: (filesDir: string, dataSubdir: string) => string;
export const getSharedPkgDir: (filesDir: string, pkg: string) => string;

export interface DaemonStartConfig {
  instanceId: string;
  dataSubdir: string;
  dpi: number;
  enableAudio: boolean;
  enableRoot: boolean;
  deviceBrand: string;
  deviceModel: string;
  adbPort: number;
  enableGms: boolean;
  gmsMode: string;
  baseImageId: string;
  useSharedApps: boolean;
  profile: string;
  customCpuset: string;
  memLimitMb: number;
  diskLimitGb: number;
  cpuCores: number;
  gpuMode: string;
  syscallMode: string;
  arm32TranslatorMode: string;
  executionMode?: string;
  refreshRate: number;
  sandboxTempDir: string;
  svboxPath: string;
  androidDir: string;
  bootMode: string;
  width: number;
  height: number;
}

export const daemonStartAsync: (cfg: DaemonStartConfig) => Promise<string>;
export const daemonStopAsync: (instanceId: string) => Promise<string>;
export const daemonFastKillAll: () => void;
export const daemonIsRunning: (instanceId: string) => boolean;
export const daemonGetStatus: (instanceId: string, syncTelemetry?: boolean) => string;
export const daemonListRunning: () => string;
export const daemonWmRpcAsync: (instanceId: string, cmd: string, timeoutMs?: number) => Promise<string>;
export const daemonPollWmEvents: (instanceId: string) => string;
export const daemonAllocDisplaySlot: (instanceId: string, pkg: string) => number;
export const daemonReleaseDisplaySlot: (instanceId: string, slot: number) => void;
export const daemonSetDisplayVisible: (instanceId: string, slot: number, visible: boolean) => void;
export const daemonNotifyWindowActive: (instanceId: string, slot: number, active: boolean) => void;
export const daemonSetRefreshRate: (instanceId: string, slot: number, hz: number) => void;
export const daemonSetMuted: (instanceId: string, muted: boolean) => void;
export const daemonSendNavKey: (instanceId: string, key: string, slot?: number) => void;
export const daemonSendScroll: (instanceId: string, slot: number, x: number, y: number, dy: number) => void;
export const daemonSendAxis: (
  instanceId: string,
  slot: number,
  x: number,
  y: number,
  dx: number,
  dy: number,
  pinch: number,
  action?: number,
  sourceType?: number
) => void;
export const setSandboxFiles: (filesDir: string) => void;
export const daemonSetDisplay0Rotation: (instanceId: string, rot: number) => void;
export const daemonSetPausedAsync: (instanceId: string, paused: boolean) => Promise<string>;
export const daemonInstallApkAsync: (instanceId: string, guestApkPath: string) => Promise<string>;
export const daemonRunGuestCmdAsync: (instanceId: string, shCmd: string, outPath: string) => Promise<boolean>;
export const daemonSetKeymap: (instanceId: string, slot: number, enabled: boolean, rulesSpec: string) => void;
export const daemonInjectNormTouch: (
  instanceId: string,
  slot: number,
  fingerId: number,
  action: number,
  nx: number,
  ny: number
) => void;
export const daemonSetHostImeActive: (instanceId: string, slot: number, active: boolean) => void;
export const daemonGetImeState: (instanceId: string) => string;
export const daemonGetIconsDir: (instanceId: string) => string;
export const runHostBenchmarkAsync: (tempDir: string) => Promise<string>;
export const probeHostEnvAndFeaturesAsync: (filesDir: string, tempDir: string) => Promise<string>;
