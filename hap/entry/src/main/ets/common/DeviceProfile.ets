import { deviceInfo } from '@kit.BasicServicesKit';
import { display, window } from '@kit.ArkUI';
import native, { HostCapabilityInfo } from 'libentry.so';
import { tr } from './I18n';

export type DeviceFormFactor = 'pc' | 'tablet' | 'foldable' | 'phone';

export interface AspectResolutionPreset {
  label: string;
  tag: string;
  key: string;
  w: number;
  h: number;
  isNative: boolean;
  locked: boolean;
}

export interface RunningMemSummary {
  instanceId: string;
  running: boolean;
  configuredMemMb: number;
}

export interface MemoryBudgetCheckResult {
  allowed: boolean;
  reason: string;
  usedBudgetMb: number;
  totalBudgetMb: number;
  runningCount: number;
  maxSlots: number;
}

let cachedFoldable: boolean | undefined = undefined;
let cachedPhoneTargetBuild: boolean | undefined = undefined;
let cachedWcmAvailable: boolean | undefined = undefined;

/**
 * Returns true when the current build has WCM (ALLOW_WRITABLE_CODE_MEMORY) active
 * (e.g. PC 2in1 edition or local phoneLocal --with-wcm A/B test build).
 * Always false on commercial 0-WCM Phone builds.
 */
export function isWcmNativeTestAvailable(cap?: HostCapabilityInfo | null): boolean {
  if (cap && cap.wcmAvailable !== undefined) {
    cachedWcmAvailable = cap.wcmAvailable === true;
    AppStorage.setOrCreate<boolean>('wcmAvailable', cachedWcmAvailable);
  }
  if (cachedWcmAvailable !== undefined) {
    return cachedWcmAvailable;
  }
  const stored: boolean | undefined = AppStorage.get<boolean>('wcmAvailable');
  return stored === true;
}

/**
 * Returns true when running in Phone Mode:
 * - Built as the Phone target (`cap.phoneTargetBuild === true`, including phoneLocal test builds), OR
 * - Running on a HarmonyOS phone or foldable form factor.
 * Phone Mode is currently restricted to Traditional Emulator Standalone Window mode
 * (Freeform / Fusion app windows will open in a future release).
 */
export function isPhoneStandaloneOnlyMode(cap?: HostCapabilityInfo | null): boolean {
  if (cap && cap.phoneTargetBuild !== undefined) {
    cachedPhoneTargetBuild = cap.phoneTargetBuild === true;
    AppStorage.setOrCreate<boolean>('phoneTargetBuild', cachedPhoneTargetBuild);
  }
  if (cachedPhoneTargetBuild === true) {
    return true;
  }
  const stored: boolean | undefined = AppStorage.get<boolean>('phoneTargetBuild');
  if (stored === true) {
    return true;
  }
  const form: DeviceFormFactor = getDeviceFormFactor();
  return form === 'phone' || form === 'foldable';
}

/**
 * Whether Fusion / Freeform standalone app windows (`AppWindowAbility`) are enabled.
 * Enabled on PC & Tablet desktop builds; deferred to a future release in Phone Mode.
 */
export function supportsFreeformAppWindow(cap?: HostCapabilityInfo | null): boolean {
  return !isPhoneStandaloneOnlyMode(cap);
}

/**
 * Whether the embedded Multi-Open Wall host is available.
 * Disabled in Phone Mode so devices always open in Traditional Emulator Standalone Window.
 */
export function supportsMultiOpenWall(cap?: HostCapabilityInfo | null): boolean {
  return supportsConcurrentRunning() && !isPhoneStandaloneOnlyMode(cap);
}

function detectIsFoldable(): boolean {
  if (cachedFoldable !== undefined) {
    return cachedFoldable;
  }
  try {
    cachedFoldable = display.isFoldable();
  } catch (_e) {
    cachedFoldable = false;
  }
  return cachedFoldable;
}

export function getDeviceFormFactor(): DeviceFormFactor {
  const override: string | undefined = AppStorage.get<string>('deviceFormOverride');
  if (override === 'pc' || override === 'tablet' || override === 'foldable' || override === 'phone') {
    return override;
  }
  if (override === 'mobile') {
    return 'phone';
  }
  const dt: string = (deviceInfo.deviceType ?? '2in1').toLowerCase();
  if (dt === '2in1' || dt === 'pc') {
    return 'pc';
  }
  if (dt === 'tablet') {
    return 'tablet';
  }
  if (detectIsFoldable()) {
    return 'foldable';
  }
  return 'phone';
}

export function isPcDevice(): boolean {
  return getDeviceFormFactor() === 'pc';
}

export function isTabletDevice(): boolean {
  return getDeviceFormFactor() === 'tablet';
}

export function isFoldableDevice(): boolean {
  return getDeviceFormFactor() === 'foldable';
}

export function isMobileDevice(): boolean {
  return getDeviceFormFactor() !== 'pc';
}

/**
 * Returns true when running on a foldable device whose screen is currently
 * unfolded / half-folded (expanded large-screen state).
 */
export function isFoldableExpanded(): boolean {
  if (!isFoldableDevice()) {
    return false;
  }
  const status: number | undefined = AppStorage.get<number>('foldStatus');
  if (status !== undefined && status !== display.FoldStatus.FOLD_STATUS_UNKNOWN) {
    if (status === display.FoldStatus.FOLD_STATUS_FOLDED) {
      return false;
    }
    return true;
  }
  const winW: number = AppStorage.get<number>('winWidthVp') ?? 0;
  return winW >= 580;
}

/**
 * Returns true when the OS windowing environment is desktop / system freeform:
 * - Always true on HarmonyOS PC (2in1).
 * - True on HarmonyOS Tablet when System Freeform (FLOATING / MAXIMIZE) is active.
 * - False on Tablet fullscreen/split, Foldable, and Phone.
 */
export function isSystemFreeformWindow(): boolean {
  const form: DeviceFormFactor = getDeviceFormFactor();
  if (form === 'pc') {
    return true;
  }
  if (form === 'tablet') {
    const ws: number | undefined = AppStorage.get<number>('windowStatusType');
    if (ws === window.WindowStatusType.FLOATING || ws === window.WindowStatusType.MAXIMIZE) {
      return true;
    }
  }
  return false;
}

/**
 * All platforms support creating, cloning, managing multiple device instances
 * and sharing apps via the Shared App Pool.
 */
export function supportsMultiInstance(): boolean {
  return true;
}

/**
 * Only PC and Tablet allow running multiple containers concurrently.
 * Phone and Foldable run at most 1 container simultaneously (thermal/memory guard).
 */
export function supportsConcurrentRunning(): boolean {
  const form: DeviceFormFactor = getDeviceFormFactor();
  return form === 'pc' || form === 'tablet';
}

/**
 * Integrated Workbench ("管理器即模拟器窗口") is used when large-screen
 * mobile form factors operate in fullscreen/split mode instead of system freeform:
 * - Tablet with System Freeform OFF (Plan A: EmbeddedUIExtensionAbility tabs)
 * - Foldable in expanded state (in-process live viewport tab)
 */
export function useIntegratedWorkbench(): boolean {
  const form: DeviceFormFactor = getDeviceFormFactor();
  if (form === 'tablet') {
    return !isSystemFreeformWindow();
  }
  if (form === 'foldable') {
    return isFoldableExpanded();
  }
  return false;
}

/**
 * Whether resolution presets should strictly follow the host screen's aspect ratio
 * (with native 100% pixel resolution unlocked only on flagship hardware).
 */
export function requiresSameAspectResolution(): boolean {
  const form: DeviceFormFactor = getDeviceFormFactor();
  if (form === 'pc') {
    return false;
  }
  if (form === 'tablet' && isSystemFreeformWindow()) {
    return false;
  }
  return true;
}

/**
 * PC keyboard/mouse mapping and automation overlay is enabled on PC and tablet,
 * hidden on phone screens.
 */
export function supportsPcKeymap(): boolean {
  const form: DeviceFormFactor = getDeviceFormFactor();
  return form === 'pc' || form === 'tablet';
}

export function getDeviceFormLabel(lang?: string): string {
  const f: DeviceFormFactor = getDeviceFormFactor();
  if (f === 'pc') return tr('HarmonyOS 电脑', 'HarmonyOS PC', lang);
  if (f === 'tablet') {
    return isSystemFreeformWindow()
      ? tr('HarmonyOS 平板 · 自由多窗', 'HarmonyOS Tablet · Freeform', lang)
      : tr('HarmonyOS 平板', 'HarmonyOS Tablet', lang);
  }
  if (f === 'foldable') {
    return isFoldableExpanded()
      ? tr('HarmonyOS 折叠屏 · 展开态', 'HarmonyOS Foldable · Expanded', lang)
      : tr('HarmonyOS 折叠屏', 'HarmonyOS Foldable', lang);
  }
  return tr('HarmonyOS 手机', 'HarmonyOS Phone', lang);
}

export function getHostCapability(filesDir: string): HostCapabilityInfo {
  try {
    const cap: HostCapabilityInfo = native.getHostCapability(filesDir);
    if (cap && cap.phoneTargetBuild !== undefined) {
      cachedPhoneTargetBuild = cap.phoneTargetBuild === true;
      AppStorage.setOrCreate<boolean>('phoneTargetBuild', cachedPhoneTargetBuild);
    }
    if (cap && cap.wcmAvailable !== undefined) {
      cachedWcmAvailable = cap.wcmAvailable === true;
      AppStorage.setOrCreate<boolean>('wcmAvailable', cachedWcmAvailable);
    }
    return cap;
  } catch (_e) {
    return {
      totalCores: 8,
      bigCores: 4,
      mediumCores: 0,
      littleCores: 4,
      maxGuestCores: 6,
      memTotalMb: 8192,
      memAvailableMb: 4096,
      safeMemBudgetMb: 7168,
      maxSingleInstanceMemMb: 6144,
      freeDiskMb: 32768,
      vulkanSupported: true,
      allowNativeResolution: false,
      perfTier: 'standard',
    };
  }
}

export function formatPerfTierLabel(_tier: string, lang?: string): string {
  return tr('本机预估性能', 'Estimated Host Performance', lang);
}

export function formatExecutionTierBadge(cap: HostCapabilityInfo | null | undefined, lang?: string): string {
  const tier: string = cap?.executionTier ?? '';
  if (tier === 'no_accel') {
    return tr('无加速（纯解释）', 'No-Accel', lang);
  }
  if (tier === 'hybrid_jit') {
    return tr('FORT 混合加速', 'FORT Hybrid', lang);
  }
  if (tier === 'tier1s_signed_hsp') {
    return tr('原生安全运行', 'Native Safe Mode', lang);
  }
  if (tier === 'tier1_native') {
    return tr('原生直通', 'Native Direct', lang);
  }
  return '';
}

/**
 * Maximum concurrent running containers allowed for the current form factor
 * and probed host RAM.
 * - Entry 8 GB HarmonyOS Tablet baseline: 3 concurrent slots (gated by dynamic RAM budget).
 * - Phone / Foldable: strictly 1 running container at a time.
 */
export function getMaxConcurrentSlots(cap: HostCapabilityInfo): number {
  const form: DeviceFormFactor = getDeviceFormFactor();
  if (form === 'phone' || form === 'foldable') {
    return 1;
  }
  if (form === 'tablet') {
    if (cap.memTotalMb >= 15360) return 5;
    if (cap.memTotalMb >= 11264) return 4;
    return 3;
  }
  // PC (2in1)
  if (cap.memTotalMb >= 23552) return 8;
  if (cap.memTotalMb >= 15360) return 5;
  return 3;
}

export function formatMbToGb(mb: number): string {
  if (mb >= 1024) {
    const gb: number = mb / 1024;
    return (Math.abs(gb - Math.round(gb)) < 0.05) ? `${Math.round(gb)} GB` : `${gb.toFixed(1)} GB`;
  }
  return `${Math.round(mb)} MB`;
}

/**
 * Dynamic memory & slot budget guard executed prior to launching any device.
 * Prevents system OOM even when slot count allows multiple devices
 * (e.g., on an 8 GB tablet with 7.0 GB safe budget: 1G + 6G blocks a 3rd device,
 * while 1.5G + 1.5G + 1.5G allows all 3).
 */
export function checkLaunchMemoryBudget(
  runningList: RunningMemSummary[],
  nextMemLimitMb: number,
  cap: HostCapabilityInfo,
  lang?: string
): MemoryBudgetCheckResult {
  const maxSlots: number = getMaxConcurrentSlots(cap);
  let runningCount: number = 0;
  let usedBudgetMb: number = 0;
  for (let i: number = 0; i < runningList.length; i++) {
    if (runningList[i].running) {
      runningCount += 1;
      const cfgMb: number = runningList[i].configuredMemMb > 0 ? runningList[i].configuredMemMb : 2048;
      usedBudgetMb += cfgMb;
    }
  }
  const totalBudgetMb: number = cap.safeMemBudgetMb > 0 ? cap.safeMemBudgetMb : 7168;

  if (runningCount >= maxSlots) {
    const reason: string = maxSlots <= 1
      ? tr(
          '当前设备仅支持同时运行 1 台虚拟设备，请先停止正在运行的设备后再启动。',
          'This device supports running 1 virtual device at a time. Please stop the running device first.',
          lang
        )
      : tr(
          `已达到本机最大同时运行数量（${maxSlots} 台），请先停止部分设备后再启动。`,
          `Maximum concurrent device limit (${maxSlots}) reached. Please stop a running device first.`,
          lang
        );
    return {
      allowed: false,
      reason: reason,
      usedBudgetMb: usedBudgetMb,
      totalBudgetMb: totalBudgetMb,
      runningCount: runningCount,
      maxSlots: maxSlots,
    };
  }

  if (runningCount > 0 && (usedBudgetMb + nextMemLimitMb) > totalBudgetMb) {
    return {
      allowed: false,
      reason: tr(
        `内存配额不足：已运行设备占用 ${formatMbToGb(usedBudgetMb)}，再启动需 ${formatMbToGb(nextMemLimitMb)}，超出本机安全上限 ${formatMbToGb(totalBudgetMb)}。请调低设备内存上限或停止部分设备。`,
        `Insufficient memory budget: running devices use ${formatMbToGb(usedBudgetMb)} and launching requires ${formatMbToGb(nextMemLimitMb)}, exceeding the safe limit of ${formatMbToGb(totalBudgetMb)}. Lower the device RAM limit or stop another device.`,
        lang
      ),
      usedBudgetMb: usedBudgetMb,
      totalBudgetMb: totalBudgetMb,
      runningCount: runningCount,
      maxSlots: maxSlots,
    };
  }

  if (cap.memAvailableMb > 0 && cap.memAvailableMb < 1024) {
    return {
      allowed: false,
      reason: tr(
        `本机当前可用内存仅剩 ${formatMbToGb(cap.memAvailableMb)}（低于 1 GB 安全线），为避免系统异常已暂缓启动。`,
        `Available host memory is only ${formatMbToGb(cap.memAvailableMb)} (below the 1 GB safety threshold). Launch paused to keep the system stable.`,
        lang
      ),
      usedBudgetMb: usedBudgetMb,
      totalBudgetMb: totalBudgetMb,
      runningCount: runningCount,
      maxSlots: maxSlots,
    };
  }

  return {
    allowed: true,
    reason: '',
    usedBudgetMb: usedBudgetMb,
    totalBudgetMb: totalBudgetMb,
    runningCount: runningCount,
    maxSlots: maxSlots,
  };
}

function align16(val: number): number {
  const aligned: number = Math.round(val / 16) * 16;
  return aligned < 320 ? 320 : aligned;
}

/**
 * Generates same-aspect-ratio resolution presets derived from the host display's
 * real pixel aspect ratio. Native 100% pixel resolution is unlocked exclusively
 * on flagship-tier devices (`cap.allowNativeResolution === true`).
 */
export function buildSameAspectResolutionPresets(
  cap: HostCapabilityInfo,
  preferLandscape: boolean,
  lang?: string
): AspectResolutionPreset[] {
  const form: DeviceFormFactor = getDeviceFormFactor();
  let rawW: number = AppStorage.get<number>('nativeScreenW') ?? 0;
  let rawH: number = AppStorage.get<number>('nativeScreenH') ?? 0;
  if (rawW < 320 || rawH < 320) {
    if (form === 'tablet') {
      rawW = 2800;
      rawH = 1840;
    } else if (form === 'foldable') {
      rawW = 2240;
      rawH = 2496;
    } else {
      rawW = 1260;
      rawH = 2720;
    }
  }
  const longSide: number = Math.max(rawW, rawH);
  const shortSide: number = Math.min(rawW, rawH);
  const nativeW: number = align16(preferLandscape ? longSide : shortSide);
  const nativeH: number = align16(preferLandscape ? shortSide : longSide);
  const ratio: number = nativeW / nativeH;

  interface ScaleSpec {
    label: string;
    tag: string;
    scale: number;
    minShort: number;
    isNative: boolean;
  }

  const specs: ScaleSpec[] = [
    {
      label: tr('省电多开', 'Eco Multi-Open', lang),
      tag: tr('推荐多开', 'Multi-Open', lang),
      scale: 0.50,
      minShort: 544,
      isNative: false,
    },
    {
      label: tr('标准均衡', 'Balanced', lang),
      tag: tr('默认推荐', 'Recommended', lang),
      scale: 0.68,
      minShort: 720,
      isNative: false,
    },
    {
      label: tr('高清画质', 'HD Quality', lang),
      tag: tr('清晰细腻', 'Crisp', lang),
      scale: 0.84,
      minShort: 960,
      isNative: false,
    },
    {
      label: tr('原生分辨率', 'Native Resolution', lang),
      tag: tr('旗舰专享', 'Flagship', lang),
      scale: 1.0,
      minShort: 1080,
      isNative: true,
    },
  ];

  const out: AspectResolutionPreset[] = [];
  const seenKeys: Set<string> = new Set<string>();
  for (let i: number = 0; i < specs.length; i++) {
    const sp: ScaleSpec = specs[i];
    let w: number = nativeW;
    let h: number = nativeH;
    if (!sp.isNative) {
      let scaledShort: number = Math.max(sp.minShort, Math.round(shortSide * sp.scale));
      if (scaledShort >= shortSide - 32) {
        scaledShort = Math.max(480, shortSide - 64);
      }
      if (preferLandscape) {
        h = align16(scaledShort);
        w = align16(h * ratio);
      } else {
        w = align16(scaledShort);
        h = align16(w / ratio);
      }
    }
    const key: string = `${w}x${h}`;
    if (!sp.isNative && seenKeys.has(key)) {
      continue;
    }
    seenKeys.add(key);
    out.push({
      label: `${sp.label} (${w}×${h})`,
      tag: sp.tag,
      key: key,
      w: w,
      h: h,
      isNative: sp.isNative,
      locked: sp.isNative && !cap.allowNativeResolution,
    });
  }
  return out;
}

/**
 * TODO(foldable-seamless-resize):
 * Future seamless fold/unfold dynamic resolution switching without reloading
 * the live rendering surface. When a foldable transitions between folded and
 * unfolded states while a container is running, compute the target logical
 * guest dimensions matching the new screen aspect ratio and push an in-place
 * display reconfiguration via wm_agent / HWC resize without tearing down the
 * active graphics session.
 */
export function computeFoldableDynamicResizeTarget(
  _expanded: boolean,
  nativeW: number,
  nativeH: number
): string {
  // TODO(foldable-seamless-resize): hook into runtime wm_agent display resize IPC
  return `${align16(nativeW)}x${align16(nativeH)}`;
}
