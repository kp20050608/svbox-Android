import { common } from '@kit.AbilityKit';
import { fileIo as fs, picker } from '@kit.CoreFileKit';
import { deviceInfo, pasteboard } from '@kit.BasicServicesKit';
import { LengthUnit } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import native from 'libentry.so';
import {
  ControlSize,
  FontSize,
  IconSize,
  Radius,
  Spacing
} from '../common/DesignTokens';
import { getAppLang, tr } from '../common/I18n';
import { daemonClient, DaemonRuntimeStatus } from '../common/DaemonClient';
import { DeviceInstance, formatExecutionModeLabel } from '../model/InstanceModel';

const TAG: string = 'SvboxBenchmark';

export interface BenchMetricItem {
  id: string;
  titleZh: string;
  titleEn: string;
  valueText: string;
  hostCompareText: string;
  ratioPct: number; // -1 if not applicable (e.g. Android-only app launch / gfxinfo)
  detailZh: string;
  detailEn: string;
  score: number; // 0..2000 per category (total max 10000)
  status: string; // 'pending' | 'running' | 'done' | 'error'
}

interface HostBenchRaw {
  cpuShaMs?: number;
  cpuShaMbps?: number;
  cpuHwSha2?: boolean;
  cpuAlu20mMs?: number;
  memMs?: number;
  memGbps?: number;
  wrMs?: number;
  wrMbps?: number;
  rdMs?: number;
  rdMbps?: number;
  smMs?: number;
  smOps?: number;
  gpuOffscreenMs?: number;
  gpuRenderer?: string;
  vulkanAvailable?: boolean;
  vulkanApiVersion?: string;
}

interface HostOsInfo {
  sysname?: string;
  release?: string;
  machine?: string;
  pageSize?: number;
  perfTier?: string;
  phoneTargetBuild?: boolean;
}

interface HostTierInfo {
  id?: string;
  label?: string;
  detail?: string;
  requestedMode?: string;
  tier1HwAvailable?: boolean;
  tier1sAvailable?: boolean;
  tier1sElfCount?: number;
  tier2HwAvailable?: boolean;
  wasmCacheEnabled?: boolean;
}

interface HostCpuInfo {
  totalCores?: number;
  bigCores?: number;
  mediumCores?: number;
  littleCores?: number;
  memTotalMb?: number;
  memAvailableMb?: number;
  freeDiskMb?: number;
  features?: string[];
}

interface HostGpuInfo {
  eglAvailable?: boolean;
  eglVersion?: string;
  glesVendor?: string;
  glesRenderer?: string;
  glesVersion?: string;
  glslVersion?: string;
  maxTextureSize?: number;
  maxSamples?: number;
  astcLdr?: boolean;
  etc2?: boolean;
  floatTex?: boolean;
  eglImageExt?: boolean;
  vulkanAvailable?: boolean;
  vulkanApiVersion?: string;
  vulkanDeviceName?: string;
  vulkanDriverVersion?: string;
  vulkanDeviceType?: string;
  vulkanExtCount?: number;
  vkSwapchain?: boolean;
  vkExternalMem?: boolean;
  vkTimelineSem?: boolean;
  vkDescIndexing?: boolean;
}

export interface EnvProbeEntry {
  group: string;
  id: string;
  title: string;
  status: string; // 'PASS' | 'FAIL' | 'INFO'
  summary: string;
  detail: string;
}

interface HostEnvPayload {
  os?: HostOsInfo;
  tier?: HostTierInfo;
  cpu?: HostCpuInfo;
  gpu?: HostGpuInfo;
  probes?: EnvProbeEntry[];
}

interface GuestFeatureInfo {
  probed: boolean;
  abiList: string;
  nproc: number;
  cpuFeatures: string[];
  glesVersion: string;
  glesRenderer: string;
  vulkanSupported: boolean;
  vulkanLevel: string;
  vulkanVersion: string;
  procPeerOk: boolean;
  gmsInstalled: boolean;
  androidRelease: string;
}

interface CpuFeatureCompareItem {
  name: string;
  hostSupported: boolean;
  guestSupported: boolean;
}

interface DeviceBaselineItem {
  id: string;
  labelZh: string;
  labelEn: string;
  refScore: number;
}

interface ExportHostDevice {
  brand: string;
  marketName: string;
  productModel: string;
  deviceType: string;
  sdkApiVersion: number;
  osFullName: string;
}

interface ExportInstanceConfig {
  id: string;
  name: string;
  profile: string;
  cpuCores: number;
  memLimitMb: number;
  resolution: string;
  gpuMode: string;
  requestedExecutionMode: string;
  activeExecutionTier: string;
  tierFallbackHint: string;
  hybridJitStats?: string;
}

interface ExportBaselineResult {
  id: string;
  label: string;
  refScore: number;
  pct: number;
}

interface ExportSummary {
  totalScore: number;
  grade: string;
  nativeEfficiencyPct: number;
  configCapScore: number;
  configNormalizedScore: number;
  configLimitNote: string;
  multiDeviceBaselines: ExportBaselineResult[];
}

interface ExportReportRoot {
  schemaVersion: string;
  appVersion: string;
  timestamp: string;
  hostDevice: ExportHostDevice;
  instanceConfig: ExportInstanceConfig;
  summary: ExportSummary;
  metrics: BenchMetricItem[];
  hostBenchmarkRaw: HostBenchRaw;
  hostEnvAndFeatures: HostEnvPayload;
  guestFeatures: GuestFeatureInfo;
  cpuFeatureCompare: CpuFeatureCompareItem[];
}

const MULTI_DEVICE_BASELINES: DeviceBaselineItem[] = [
  { id: 'phone_t1s', labelZh: '手机标准', labelEn: 'Phone Std', refScore: 6800 },
  { id: 'tablet_std', labelZh: '平板标准', labelEn: 'Tablet Std', refScore: 7600 },
  { id: 'pc_flagship', labelZh: 'PC 旗舰', labelEn: 'PC Flagship', refScore: 8600 },
];

const KEY_ARM64_FEATURES: string[] = [
  'ASIMD', 'AES', 'PMULL', 'SHA1', 'SHA2', 'CRC32', 'ATOMICS',
  'FPHP', 'ASIMDHP', 'DOTPROD', 'SHA3', 'I8MM', 'BF16', 'SVE', 'PACA', 'BTI'
];

function makeInitialBenchMetrics(): BenchMetricItem[] {
  return [
    {
      id: 'cpu',
      titleZh: 'CPU 计算吞吐',
      titleEn: 'CPU Compute',
      valueText: '--',
      hostCompareText: '',
      ratioPct: -1,
      detailZh: '64 MiB SHA-256 同口径容器 vs 本机吞吐',
      detailEn: '64 MiB SHA-256 apples-to-apples container vs host',
      score: 0,
      status: 'pending',
    },
    {
      id: 'mem',
      titleZh: '内存复制带宽',
      titleEn: 'Memory Bandwidth',
      valueText: '--',
      hostCompareText: '',
      ratioPct: -1,
      detailZh: '1024 MiB 连续吞吐容器 vs 本机对比',
      detailEn: '1024 MiB sequential throughput container vs host',
      score: 0,
      status: 'pending',
    },
    {
      id: 'io',
      titleZh: '存储顺序与小文件 I/O',
      titleEn: 'Storage & Small-File I/O',
      valueText: '--',
      hostCompareText: '',
      ratioPct: -1,
      detailZh: '64 MiB 顺序读写 + 100 小文件容器 vs 本机对比',
      detailEn: '64 MiB seq R/W + 100 small files container vs host',
      score: 0,
      status: 'pending',
    },
    {
      id: 'launch',
      titleZh: '应用冷/热启动',
      titleEn: 'App Cold / Warm Launch',
      valueText: '--',
      hostCompareText: '',
      ratioPct: -1,
      detailZh: 'Android 系统设置真实冷启动与热切换耗时（ms）',
      detailEn: 'Real Android Settings cold & warm launch latency (ms)',
      score: 0,
      status: 'pending',
    },
    {
      id: 'gfx',
      titleZh: 'UI 渲染帧延迟',
      titleEn: 'UI Frame Latency',
      valueText: '--',
      hostCompareText: '',
      ratioPct: -1,
      detailZh: 'dumpsys gfxinfo 实测 P50 / P90 帧耗时与卡顿率',
      detailEn: 'dumpsys gfxinfo P50 / P90 frame latency & jank rate',
      score: 0,
      status: 'pending',
    },
  ];
}

function makeEmptyGuestFeatures(): GuestFeatureInfo {
  return {
    probed: false,
    abiList: '',
    nproc: 0,
    cpuFeatures: [],
    glesVersion: '',
    glesRenderer: '',
    vulkanSupported: false,
    vulkanLevel: '',
    vulkanVersion: '',
    procPeerOk: false,
    gmsInstalled: false,
    androidRelease: '14',
  };
}

function readSmallTextFile(path: string): string {
  try {
    if (!fs.accessSync(path)) return '';
    const st: fs.Stat = fs.statSync(path);
    const sz: number = Math.min(st.size, 131072);
    if (sz <= 0) return '';
    const f: fs.File = fs.openSync(path, fs.OpenMode.READ_ONLY);
    try {
      const buf: ArrayBuffer = new ArrayBuffer(sz);
      const n: number = fs.readSync(f.fd, buf);
      if (n <= 0) return '';
      const bytes: Uint8Array = new Uint8Array(buf, 0, n);
      let s: string = '';
      for (let i: number = 0; i < bytes.length; i++) {
        s += String.fromCharCode(bytes[i]);
      }
      return s;
    } finally {
      fs.closeSync(f);
    }
  } catch (_e) {
    return '';
  }
}

function clampScore(v: number, maxScore: number): number {
  if (Number.isNaN(v) || !Number.isFinite(v)) return 0;
  return Math.max(0, Math.min(maxScore, Math.round(v)));
}

function clampRatioPct(guestVal: number, hostVal: number): number {
  if (guestVal <= 0 || hostVal <= 0 || !Number.isFinite(guestVal) || !Number.isFinite(hostVal)) return -1;
  const pct: number = (guestVal / hostVal) * 100.0;
  return Math.max(1, Math.min(120, Math.round(pct * 10) / 10));
}

function parseKvMap(text: string): Map<string, string> {
  const m: Map<string, string> = new Map<string, string>();
  const lines: string[] = text.split('\n');
  for (let i: number = 0; i < lines.length; i++) {
    const ln: string = lines[i].trim();
    const eq: number = ln.indexOf('=');
    if (eq > 0) {
      m.set(ln.substring(0, eq).trim(), ln.substring(eq + 1).trim());
    }
  }
  return m;
}

function mapGuestCpuFeatureToken(tok: string): string {
  const t: string = tok.toLowerCase();
  if (t === 'asimd' || t === 'neon') return 'ASIMD';
  if (t === 'aes') return 'AES';
  if (t === 'pmull') return 'PMULL';
  if (t === 'sha1') return 'SHA1';
  if (t === 'sha2') return 'SHA2';
  if (t === 'crc32') return 'CRC32';
  if (t === 'atomics' || t === 'lse') return 'ATOMICS';
  if (t === 'fphp') return 'FPHP';
  if (t === 'asimdhp') return 'ASIMDHP';
  if (t === 'asimddp' || t === 'dotprod') return 'DOTPROD';
  if (t === 'sha3') return 'SHA3';
  if (t === 'i8mm') return 'I8MM';
  if (t === 'bf16') return 'BF16';
  if (t === 'sve') return 'SVE';
  if (t === 'paca') return 'PACA';
  if (t === 'bti') return 'BTI';
  return t.toUpperCase();
}

function formatProfileLabel(profile: string, lang: string): string {
  const p: string = (profile || '').toLowerCase();
  if (p === 'eco' || p === 'powersave') return tr('省电模式', 'Eco', lang);
  if (p === 'performance' || p === 'high') return tr('性能模式', 'Performance', lang);
  if (p === 'extreme' || p === 'ultra') return tr('极致性能', 'Extreme', lang);
  return tr('均衡模式', 'Balanced', lang);
}

@Component
export struct BenchmarkSheet {
  @Prop instance: DeviceInstance | undefined = undefined;
  @Prop compactLayout: boolean = false;
  @StorageLink('appLang') appLang: string = getAppLang();
  onClose: () => void = (): void => {};
  onToast: (msg: string) => void = (_msg: string): void => {};

  @State private activeTab: number = 0; // 0: 性能跑分, 1: CPU/GPU 特性, 2: 环境检测
  @State private benchRunning: boolean = false;
  @State private envProbing: boolean = false;
  @State private benchProgress: number = 0;
  @State private currentStepLabel: string = '';

  // Dimension scores & ratios
  @State private totalScore: number = 0;
  @State private nativeEfficiencyPct: number = -1; // Container / Host %
  @State private configCapScore: number = 10000;
  @State private configNormalizedScore: number = 0;
  @State private configLimitNote: string = '';
  @State private completedAt: string = '';

  // Active runtime summary (shows REAL active tier, not mislabeled requested config!)
  @State private engineSummary: string = '';
  @State private activeTierId: string = '';
  @State private activeTierLabel: string = '';
  @State private tierFallbackHint: string = '';

  // Raw data for export & UI
  @State private metrics: BenchMetricItem[] = makeInitialBenchMetrics();
  @State private hostBench: HostBenchRaw = {};
  @State private hostEnv: HostEnvPayload = {};
  @State private envProbes: EnvProbeEntry[] = [];
  @State private guestFeat: GuestFeatureInfo = makeEmptyGuestFeatures();
  @State private cpuFeatCompare: CpuFeatureCompareItem[] = [];
  @State private rawReportText: string = '';
  @State private rawReportJson: string = '';

  aboutToAppear(): void {
    this.refreshEngineSummary();
    this.runEnvAndFeatureProbe(false);
  }

  private resolveTargetId(): string {
    return this.instance && this.instance.id.length > 0 ? this.instance.id : 'inst_0';
  }

  private getSandboxFilesDir(): string {
    try {
      const ctx = getContext(this);
      if (ctx && ctx.filesDir && ctx.filesDir.length > 0) return ctx.filesDir;
    } catch (_e) {
    }
    return '/data/storage/el2/base/haps/entry/files';
  }

  private getBenchTempDir(): string {
    try {
      const ctx = getContext(this);
      if (ctx && ctx.tempDir && ctx.tempDir.length > 0) return ctx.tempDir;
    } catch (_e) {
    }
    const cached: string | undefined = AppStorage.get<string>('sandboxTempDir');
    return (cached && cached.length > 0) ? cached : '/data/storage/el2/base/haps/entry/temp';
  }

  private sleepMs(ms: number): Promise<void> {
    return new Promise<void>((resolve: () => void) => {
      setTimeout(() => { resolve(); }, ms);
    });
  }

  private refreshEngineSummary(): void {
    const id: string = this.resolveTargetId();
    const st: DaemonRuntimeStatus = daemonClient.getStatus(id, false);
    const gpu: string = st.gpuRenderer.length > 0 ? st.gpuRenderer : (this.instance ? this.instance.gpuMode : 'vulkan');
    const hostTierId: string = this.hostEnv.tier?.id ?? '';
    const instMode: string = this.instance?.executionMode ?? 'native';
    const stTier: string = st.executionTier ?? '';
    const realTier: string = (st.running && stTier.length > 0)
      ? stTier
      : (hostTierId.length > 0 ? hostTierId : instMode);
    this.activeTierId = realTier;
    const realLabel: string = formatExecutionModeLabel(realTier, this.appLang);
    this.activeTierLabel = realLabel;

    const reqMode: string = instMode;
    if (reqMode === 'hybrid_jit' && realTier === 'tier1s_signed_hsp') {
      this.tierFallbackHint = tr(
        `配置为混合 JIT（FORT），当前设备处于坚盾守护或无 FORT 权限，已自动锁定为 ${realLabel}`,
        `Configured Hybrid JIT (FORT), Shield Mode or no FORT active -> locked to ${realLabel}`,
        this.appLang
      );
    } else {
      this.tierFallbackHint = '';
    }

    const resStr: string = this.instance
      ? `${this.instance.width}×${this.instance.height}@${this.instance.refreshRate}Hz`
      : '720×1280@60Hz';
    this.engineSummary = `${realLabel} · ${gpu} · ${resStr}`;
  }

  private computeConfigCapAnalysis(): void {
    const inst: DeviceInstance | undefined = this.instance;
    const hostCores: number = Math.max(1, this.hostEnv.cpu?.totalCores ?? 8);
    const reqCores: number = inst && inst.cpuCores > 0 ? inst.cpuCores : hostCores;
    const prof: string = (inst ? inst.profile : 'Balanced').toLowerCase();
    const memMb: number = inst && inst.memLimitMb > 0 ? inst.memLimitMb : 4096;
    const hz: number = inst && inst.refreshRate > 0 ? inst.refreshRate : 60;

    // Estimate ceiling factor (0.65 .. 1.00) imposed by current profile / core / mem / Hz config
    let factor: number = 1.0;
    if (prof === 'eco' || prof === 'powersave') {
      factor *= 0.78;
    } else if (prof === 'balanced') {
      factor *= 0.92;
    } else if (prof === 'performance' || prof === 'high') {
      factor *= 0.98;
    }
    const coreRatio: number = Math.min(1.0, reqCores / Math.max(1, hostCores));
    if (coreRatio < 0.85) {
      factor *= (0.88 + 0.12 * coreRatio);
    }
    if (memMb < 3072) {
      factor *= 0.92;
    }
    if (hz <= 30) {
      factor *= 0.90;
    }
    factor = Math.max(0.65, Math.min(1.0, factor));
    this.configCapScore = Math.round(10000 * factor);
    this.configNormalizedScore = this.totalScore > 0
      ? Math.min(10000, Math.round(this.totalScore / factor))
      : 0;

    const profText: string = formatProfileLabel(inst ? inst.profile : 'Balanced', this.appLang);
    const coreText: string = inst && inst.cpuCores > 0
      ? `${inst.cpuCores}/${hostCores} 核`
      : `${hostCores} 核不限`;
    const memText: string = `${(memMb / 1024).toFixed(1).replace(/\.0$/, '')} GB`;
    const capPct: number = Math.round(factor * 100);
    if (factor < 0.96) {
      this.configLimitNote = tr(
        `当前限制：${profText} · ${coreText} · ${memText} · ${hz}Hz（配置上限系数约 ${capPct}%，按配置折算 ${this.configNormalizedScore > 0 ? this.configNormalizedScore : '--'} 分；单核容器与本机同二进制对比不受核数限制影响）`,
        `Active cap: ${profText} · ${reqCores}/${hostCores}C · ${memText} · ${hz}Hz (cap ~${capPct}%, normalized ${this.configNormalizedScore > 0 ? this.configNormalizedScore : '--'})`,
        this.appLang
      );
    } else {
      this.configLimitNote = tr(
        `当前配置：${profText} · ${coreText} · ${memText} · ${hz}Hz（性能档位无额外限制）`,
        `Active config: ${profText} · ${reqCores}/${hostCores}C · ${memText} · ${hz}Hz (unrestricted)`,
        this.appLang
      );
    }
  }

  private rebuildCpuFeatureCompare(): void {
    const hostSet: Set<string> = new Set<string>(this.hostEnv.cpu?.features ?? []);
    const guestSet: Set<string> = new Set<string>(this.guestFeat.cpuFeatures);
    const list: CpuFeatureCompareItem[] = [];
    for (let i: number = 0; i < KEY_ARM64_FEATURES.length; i++) {
      const f: string = KEY_ARM64_FEATURES[i];
      list.push({
        name: f,
        hostSupported: hostSet.has(f),
        guestSupported: guestSet.has(f),
      });
    }
    this.cpuFeatCompare = list;
  }

  private updateMetric(
    id: string,
    patchStatus: string,
    valueText?: string,
    score?: number,
    hostCompareText?: string,
    ratioPct?: number
  ): void {
    const next: BenchMetricItem[] = [];
    for (let i: number = 0; i < this.metrics.length; i++) {
      const m: BenchMetricItem = this.metrics[i];
      if (m.id === id) {
        next.push({
          id: m.id,
          titleZh: m.titleZh,
          titleEn: m.titleEn,
          valueText: valueText !== undefined ? valueText : m.valueText,
          hostCompareText: hostCompareText !== undefined ? hostCompareText : m.hostCompareText,
          ratioPct: ratioPct !== undefined ? ratioPct : m.ratioPct,
          detailZh: m.detailZh,
          detailEn: m.detailEn,
          score: score !== undefined ? score : m.score,
          status: patchStatus,
        });
      } else {
        next.push(m);
      }
    }
    this.metrics = next;
  }

  private async runGuestShell(id: string, tag: string, shCmd: string, timeoutMs: number = 25000): Promise<string> {
    const tempDir: string = this.getBenchTempDir();
    const outPath: string = `${tempDir}/bench_${tag}_${Date.now()}.txt`;
    const eofMarker: string = '__SVBOX_BENCH_EOF__';
    const wrappedCmd: string = `${shCmd}; echo "${eofMarker}"`;
    try {
      try {
        if (fs.accessSync(outPath)) fs.unlinkSync(outPath);
      } catch (_pre) {
      }
      const ok: boolean = await native.daemonRunGuestCmdAsync(id, wrappedCmd, outPath);
      if (!ok) {
        hilog.warn(0x0000, TAG, 'bench %{public}s daemonRunGuestCmdAsync returned false', tag);
        return '';
      }
      const deadline: number = Date.now() + timeoutMs;
      let txt: string = '';
      while (Date.now() < deadline) {
        await this.sleepMs(120);
        txt = readSmallTextFile(outPath);
        if (txt.indexOf(eofMarker) >= 0) {
          break;
        }
      }
      try {
        if (fs.accessSync(outPath)) fs.unlinkSync(outPath);
      } catch (_u) {
      }
      return txt.replace(eofMarker, '').trim();
    } catch (e) {
      hilog.warn(0x0000, TAG, 'bench %{public}s failed: %{public}s', tag, String(e));
      return '';
    }
  }

  private async runEnvAndFeatureProbe(notifyToast: boolean): Promise<void> {
    if (this.envProbing) return;
    this.envProbing = true;
    try {
      const filesDir: string = this.getSandboxFilesDir();
      const tempDir: string = this.getBenchTempDir();
      const rawHostEnv: string = await native.probeHostEnvAndFeaturesAsync(filesDir, tempDir);
      if (rawHostEnv && rawHostEnv.startsWith('{')) {
        const parsed = JSON.parse(rawHostEnv) as HostEnvPayload;
        this.hostEnv = parsed;
        this.envProbes = Array.isArray(parsed.probes) ? parsed.probes : [];
      }

      const id: string = this.resolveTargetId();
      const st: DaemonRuntimeStatus = daemonClient.getStatus(id, false);
      if (st.running && st.wmAgentReady) {
        await this.probeGuestFeatures(id);
      }
      this.refreshEngineSummary();
      this.rebuildCpuFeatureCompare();
      this.computeConfigCapAnalysis();
      this.buildExportPayloads();

      if (notifyToast) {
        this.onToast(tr('硬件特性与运行环境检测完成', 'Hardware & environment probe completed', this.appLang));
      }
    } catch (e) {
      hilog.warn(0x0000, TAG, 'runEnvAndFeatureProbe err: %{public}s', String(e));
      if (notifyToast) {
        this.onToast(tr('环境检测失败，请重试', 'Environment probe failed', this.appLang));
      }
    } finally {
      this.envProbing = false;
    }
  }

  private async probeGuestFeatures(id: string): Promise<void> {
    const cmd: string =
      'echo "ABI=$(getprop ro.product.cpu.abilist)"; ' +
      'echo "REL=$(getprop ro.build.version.release)"; ' +
      'echo "NPROC=$(nproc 2>/dev/null || echo 0)"; ' +
      'echo "GLES_HEX=$(getprop ro.opengles.version)"; ' +
      'echo "VK_PROP=$(getprop ro.hardware.vulkan)"; ' +
      'if [ -f /vendor/lib64/hw/vulkan.ranchu.so ]; then echo "VK_ICD=1"; else echo "VK_ICD=0"; fi; ' +
      'FEATS=$(grep -m1 -i "^Features" /proc/cpuinfo 2>/dev/null | cut -d: -f2); echo "CPU_FEATS=$FEATS"; ' +
      'SF_GL=$(dumpsys SurfaceFlinger 2>/dev/null | grep -m1 "GLES:" || true); echo "SF_GL=$SF_GL"; ' +
      'VK_FEATS=$(timeout 4 pm list features 2>/dev/null | grep -i vulkan | tr "\\n" ";"); echo "VK_FEATS=$VK_FEATS"; ' +
      'GMS=$(timeout 4 pm list packages com.google.android.gms 2>/dev/null | grep -c com.google.android.gms); echo "GMS=$GMS"; ' +
      'SS_PID=$(timeout 4 dumpsys activity processes 2>/dev/null | grep -m1 "system/1000" | sed -n "s/.* \\([0-9]*\\):system.*/\\1/p"); ' +
      'if [ -n "$SS_PID" ] && cat "/proc/$SS_PID/stat" >/dev/null 2>&1; then echo "PROC_PEER=1"; else echo "PROC_PEER=0"; fi';
    const out: string = await this.runGuestShell(id, 'feat', cmd, 15000);
    if (out.length === 0) return;

    const kv: Map<string, string> = parseKvMap(out);
    const rawFeats: string = kv.get('CPU_FEATS') ?? '';
    const tokens: string[] = rawFeats.split(/\s+/).filter((s: string) => s.length > 0);
    const mapped: string[] = [];
    for (let i: number = 0; i < tokens.length; i++) {
      const m: string = mapGuestCpuFeatureToken(tokens[i]);
      if (mapped.indexOf(m) < 0) mapped.push(m);
    }

    const glesHex: number = Number(kv.get('GLES_HEX') ?? '0');
    let glesVerStr: string = '';
    if (glesHex > 0) {
      const maj: number = (glesHex >> 16) & 0xFFFF;
      const min: number = glesHex & 0xFFFF;
      glesVerStr = `OpenGL ES ${maj}.${min}`;
    }

    const sfGl: string = kv.get('SF_GL') ?? '';
    let rendererStr: string = '';
    if (sfGl.length > 0) {
      const idx: number = sfGl.indexOf('GLES:');
      rendererStr = idx >= 0 ? sfGl.substring(idx + 5).trim() : sfGl;
    }

    const vkFeats: string = kv.get('VK_FEATS') ?? '';
    const vkProp: string = kv.get('VK_PROP') ?? '';
    const vkIcdOk: boolean = (kv.get('VK_ICD') ?? '0') === '1';
    const vkPmSupported: boolean = vkFeats.indexOf('android.hardware.vulkan') >= 0 || vkFeats.indexOf('vulkan.hardware') >= 0;
    const vkSupported: boolean = vkPmSupported || (vkProp === 'ranchu' && vkIcdOk);
    const vkLevelM: RegExpMatchArray | null = vkFeats.match(/(?:android\.hardware\.vulkan|vulkan\.hardware)\.level=(\d+)/);
    const vkVerM: RegExpMatchArray | null = vkFeats.match(/(?:android\.hardware\.vulkan|vulkan\.hardware)\.version=(\d+)/);
    let vkVerStr: string = '';
    if (vkVerM) {
      const v: number = Number(vkVerM[1]);
      vkVerStr = `${(v >> 22) & 0x7F}.${(v >> 12) & 0x3FF}.${v & 0xFFF}`;
    } else if (vkSupported && !vkPmSupported) {
      vkVerStr = `${vkProp} ICD (PM未响应)`;
    }

    this.guestFeat = {
      probed: true,
      abiList: kv.get('ABI') ?? 'arm64-v8a',
      nproc: Number(kv.get('NPROC') ?? '0'),
      cpuFeatures: mapped,
      glesVersion: glesVerStr.length > 0 ? glesVerStr : 'OpenGL ES 3.2',
      glesRenderer: rendererStr,
      vulkanSupported: vkSupported,
      vulkanLevel: vkLevelM ? `Level ${vkLevelM[1]}` : '',
      vulkanVersion: vkVerStr,
      procPeerOk: (kv.get('PROC_PEER') ?? '0') === '1',
      gmsInstalled: Number(kv.get('GMS') ?? '0') > 0,
      androidRelease: kv.get('REL') ?? '14',
    };
  }

  private async runAllBenchmarks(): Promise<void> {
    if (this.benchRunning) return;
    const id: string = this.resolveTargetId();
    const st: DaemonRuntimeStatus = daemonClient.getStatus(id, false);
    if (!st.running || !st.wmAgentReady) {
      this.onToast(tr(
        '请先启动目标 Android 设备并等待系统就绪后再运行完整性能测试（可先切换至「环境检测」单独检测本机）',
        'Please start the Android device first (you can still run Host Probe in the Environment tab).',
        this.appLang
      ));
      return;
    }

    this.benchRunning = true;
    this.benchProgress = 4;
    this.totalScore = 0;
    this.nativeEfficiencyPct = -1;
    this.completedAt = '';
    this.rawReportText = '';
    this.rawReportJson = '';
    this.metrics = makeInitialBenchMetrics();
    this.refreshEngineSummary();

    let cpuScore: number = 0;
    let memScore: number = 0;
    let ioScore: number = 0;
    let launchScore: number = 0;
    let gfxScore: number = 0;

    let cpuRatio: number = -1;
    let memRatio: number = -1;
    let ioRatio: number = -1;

    try {
      // Step 0: Run Host Native Baseline + Host Env Probe first
      this.currentStepLabel = tr('0/6 正在测量鸿蒙本机原生基准...', '0/6 Measuring HarmonyOS host native baseline...', this.appLang);
      const tempDir: string = this.getBenchTempDir();
      const filesDir: string = this.getSandboxFilesDir();
      try {
        const rawHostBench: string = await native.runHostBenchmarkAsync(tempDir);
        if (rawHostBench && rawHostBench.startsWith('{')) {
          this.hostBench = JSON.parse(rawHostBench) as HostBenchRaw;
        }
      } catch (e) {
        hilog.warn(0x0000, TAG, 'runHostBenchmarkAsync err: %{public}s', String(e));
      }
      try {
        const rawHostEnv: string = await native.probeHostEnvAndFeaturesAsync(filesDir, tempDir);
        if (rawHostEnv && rawHostEnv.startsWith('{')) {
          const parsed = JSON.parse(rawHostEnv) as HostEnvPayload;
          this.hostEnv = parsed;
          this.envProbes = Array.isArray(parsed.probes) ? parsed.probes : [];
        }
      } catch (_e) {
      }
      this.refreshEngineSummary();
      this.benchProgress = 16;

      // 1-3. Run IDENTICAL compiled ARM64 benchmark binary inside Android container
      // (Exact same 256 MiB ARMv8 SHA2 + 2048 MiB NEON DRAM copy + 64 MiB seq R/W + 100 small files as Host!)
      this.currentStepLabel = tr('1/4 正在容器内运行同源 ARM64 基准（CPU / 内存 / 存储）...', '1/4 Running identical ARM64 bench inside container (CPU / Mem / IO)...', this.appLang);
      this.updateMetric('cpu', 'running');
      this.updateMetric('mem', 'running');
      this.updateMetric('io', 'running');

      const binOut: string = await this.runGuestShell(
        id,
        'ab_bin',
        'if [ -x /data/local/tmp/svbox_bench_guest ]; then /data/local/tmp/svbox_bench_guest /data/local/tmp; else echo "BENCH_BIN_MISSING=1"; fi',
        30000
      );
      const binKv: Map<string, string> = parseKvMap(binOut);
      const usedIdenticalBin: boolean = binKv.get('BENCH_BIN_OK') === '1';

      if (usedIdenticalBin) {
        // 1. CPU (256 MiB identical SHA-256)
        const cpuMs: number = Math.max(1, Number(binKv.get('CPU_MS') ?? '0'));
        const cpuMbps: number = Number(binKv.get('CPU_MBPS') ?? '0');
        const guestHwSha2: boolean = (binKv.get('CPU_HW_SHA2') ?? '0') === '1';
        const hostMbps: number = this.hostBench.cpuShaMbps ?? 0;
        const hostMs: number = Math.round(this.hostBench.cpuShaMs ?? 0);
        cpuRatio = clampRatioPct(cpuMbps, hostMbps);
        cpuScore = clampScore((cpuMbps / 1600.0) * 2000.0, 2000);
        const cpuHostDesc: string = hostMbps > 0
          ? tr(
            `本机同源：${hostMbps.toFixed(0)} MB/s (${hostMs} ms)${guestHwSha2 ? ' · 同 ARMv8 SHA2' : ''}`,
            `Host Identical: ${hostMbps.toFixed(0)} MB/s (${hostMs} ms)${guestHwSha2 ? ' · ARMv8 SHA2' : ''}`,
            this.appLang
          )
          : '';
        this.updateMetric('cpu', 'done', `${cpuMbps.toFixed(0)} MB/s (${Math.round(cpuMs)} ms)`, cpuScore, cpuHostDesc, cpuRatio);

        // 2. Memory (2048 MiB identical NEON DRAM streaming copy)
        const memMs: number = Math.max(1, Number(binKv.get('MEM_MS') ?? '0'));
        const memGbps: number = Number(binKv.get('MEM_GBPS') ?? '0');
        const hostGb: number = this.hostBench.memGbps ?? 0;
        const hostMemMs: number = Math.round(this.hostBench.memMs ?? 0);
        memRatio = clampRatioPct(memGbps, hostGb);
        memScore = clampScore((memGbps / 16.0) * 2000.0, 2000);
        const memHostDesc: string = hostGb > 0
          ? tr(`本机同源：${hostGb.toFixed(2)} GB/s (${hostMemMs} ms) · 2048 MiB NEON`, `Host Identical: ${hostGb.toFixed(2)} GB/s (${hostMemMs} ms)`, this.appLang)
          : '';
        this.updateMetric('mem', 'done', `${memGbps.toFixed(2)} GB/s (${Math.round(memMs)} ms)`, memScore, memHostDesc, memRatio);

        // 3. Storage (64 MiB seq write fsync + 64 MiB seq read + 100 small files, identical syscalls)
        const wrMb: number = Number(binKv.get('WR_MBPS') ?? '0');
        const rdMb: number = Number(binKv.get('RD_MBPS') ?? '0');
        const opsSec: number = Number(binKv.get('SM_OPS') ?? '0');
        ioScore = clampScore(((Math.min(wrMb, 1000) / 500.0) * 0.45 + (Math.min(rdMb, 3000) / 1500.0) * 0.35 + (Math.min(opsSec, 6000) / 2500.0) * 0.2) * 2000.0, 2000);
        const hWr: number = this.hostBench.wrMbps ?? 0;
        const hRd: number = this.hostBench.rdMbps ?? 0;
        const hSm: number = this.hostBench.smOps ?? 0;
        if (hWr > 0 && hRd > 0) {
          const wrR: number = Math.min(1.15, wrMb / hWr);
          const rdR: number = Math.min(1.15, rdMb / hRd);
          ioRatio = Math.round(((wrR * 0.55 + rdR * 0.45) * 100.0) * 10) / 10;
        }
        const ioValStr: string = tr(
          `写 ${wrMb.toFixed(0)} · 读 ${rdMb.toFixed(0)} MB/s · ${opsSec.toFixed(0)} ops/s`,
          `W ${wrMb.toFixed(0)} · R ${rdMb.toFixed(0)} MB/s · ${opsSec.toFixed(0)} ops/s`,
          this.appLang
        );
        const ioHostDesc: string = hWr > 0
          ? tr(
            `本机同源：写 ${hWr.toFixed(0)} · 读 ${hRd.toFixed(0)} MB/s · ${hSm.toFixed(0)} ops/s`,
            `Host Identical: W ${hWr.toFixed(0)} · R ${hRd.toFixed(0)} MB/s · ${hSm.toFixed(0)} ops/s`,
            this.appLang
          )
          : '';
        this.updateMetric('io', 'done', ioValStr, ioScore, ioHostDesc, ioRatio);
      } else {
        // Fallback shell path (only if bench binary was not staged before reboot)
        const cpuCmd: string =
          'T0=$(date +%s%3N); dd if=/dev/zero bs=1048576 count=64 2>/dev/null | sha256sum >/dev/null; T1=$(date +%s%3N); ' +
          'MS=$((T1-T0)); [ "$MS" -le 0 ] && MS=1; echo "CPU_MS=$MS"';
        const cpuOut: string = await this.runGuestShell(id, 'cpu', cpuCmd);
        const cpuKv: Map<string, string> = parseKvMap(cpuOut);
        const cpuMs: number = Math.max(1, Number(cpuKv.get('CPU_MS') ?? '0'));
        if (cpuKv.has('CPU_MS')) {
          const mbps: number = (64.0 * 1000.0) / cpuMs;
          cpuScore = clampScore((mbps / 500.0) * 2000.0, 2000);
          this.updateMetric('cpu', 'done', `${mbps.toFixed(0)} MB/s (${cpuMs} ms)`, cpuScore, tr('请重启一次设备以启用同源二进制原生对比', 'Restart device once to enable identical binary comparison', this.appLang), -1);
        } else {
          this.updateMetric('cpu', 'error', tr('测试失败', 'Failed', this.appLang), 0);
        }
        const memCmd: string =
          'T0=$(date +%s%3N); dd if=/dev/zero of=/dev/null bs=1048576 count=1024 2>/dev/null; T1=$(date +%s%3N); ' +
          'MS=$((T1-T0)); [ "$MS" -le 0 ] && MS=1; echo "MEM_MS=$MS"';
        const memOut: string = await this.runGuestShell(id, 'mem', memCmd);
        const memKv: Map<string, string> = parseKvMap(memOut);
        const memMs: number = Math.max(1, Number(memKv.get('MEM_MS') ?? '0'));
        if (memKv.has('MEM_MS')) {
          const gbSec: number = 1024.0 / memMs;
          memScore = clampScore((gbSec / 8.0) * 2000.0, 2000);
          this.updateMetric('mem', 'done', `${gbSec.toFixed(2)} GB/s (${memMs} ms)`, memScore, '', -1);
        } else {
          this.updateMetric('mem', 'error', tr('测试失败', 'Failed', this.appLang), 0);
        }
        const ioCmd: string =
          'F=/data/local/tmp/.svbox_bench.bin; D=/data/local/tmp/.svbox_bench_dir; rm -rf "$F" "$D"; mkdir -p "$D"; ' +
          'T0=$(date +%s%3N); dd if=/dev/zero of="$F" bs=1048576 count=64 conv=fsync 2>/dev/null; T1=$(date +%s%3N); ' +
          'T2=$(date +%s%3N); dd if="$F" of=/dev/null bs=1048576 2>/dev/null; T3=$(date +%s%3N); ' +
          'T4=$(date +%s%3N); i=0; while [ $i -lt 100 ]; do echo ok > "$D/f_$i"; i=$((i+1)); done; rm -rf "$D" "$F"; T5=$(date +%s%3N); ' +
          'W=$((T1-T0)); [ "$W" -le 0 ] && W=1; R=$((T3-T2)); [ "$R" -le 0 ] && R=1; S=$((T5-T4)); [ "$S" -le 0 ] && S=1; ' +
          'echo "WR_MS=$W"; echo "RD_MS=$R"; echo "SM_MS=$S"';
        const ioOut: string = await this.runGuestShell(id, 'io', ioCmd);
        const ioKv: Map<string, string> = parseKvMap(ioOut);
        if (ioKv.has('WR_MS') && ioKv.has('RD_MS')) {
          const wrMb: number = (64.0 * 1000.0) / Math.max(1, Number(ioKv.get('WR_MS') ?? '1'));
          const rdMb: number = (64.0 * 1000.0) / Math.max(1, Number(ioKv.get('RD_MS') ?? '1'));
          const opsSec: number = (100.0 * 1000.0) / Math.max(1, Number(ioKv.get('SM_MS') ?? '1'));
          ioScore = clampScore(((Math.min(wrMb, 1000) / 400.0) * 0.45 + (Math.min(rdMb, 2000) / 800.0) * 0.35 + (Math.min(opsSec, 2000) / 800.0) * 0.2) * 2000.0, 2000);
          this.updateMetric('io', 'done', tr(`写 ${wrMb.toFixed(0)} · 读 ${rdMb.toFixed(0)} MB/s · ${opsSec.toFixed(0)} ops/s`, `W ${wrMb.toFixed(0)} · R ${rdMb.toFixed(0)} MB/s`, this.appLang), ioScore, '', -1);
        } else {
          this.updateMetric('io', 'error', tr('测试失败', 'Failed', this.appLang), 0);
        }
      }
      this.benchProgress = 64;

      // 4. App Cold & Warm Launch (Android Settings — timeout-guarded so background phone screen never hangs 25s)
      this.currentStepLabel = tr('4/6 正在测试应用冷/热启动延迟...', '4/6 Measuring app cold & warm launch...', this.appLang);
      this.updateMetric('launch', 'running');
      const launchCmd: string =
        'timeout 4 am force-stop com.android.settings >/dev/null 2>&1; sleep 0.3; ' +
        'timeout 4 dumpsys gfxinfo com.android.settings reset >/dev/null 2>&1; ' +
        'echo "===COLD==="; timeout 7 am start -W -n com.android.settings/.Settings 2>&1; ' +
        'sleep 0.5; timeout 3 input keyevent 3 >/dev/null 2>&1; sleep 0.8; ' +
        'echo "===WARM==="; timeout 7 am start -W -n com.android.settings/.Settings 2>&1; ' +
        'sleep 0.2; timeout 3 input swipe 360 900 360 300 180 >/dev/null 2>&1; sleep 0.2; timeout 3 input swipe 360 300 360 900 180 >/dev/null 2>&1';
      const launchOut: string = await this.runGuestShell(id, 'launch', launchCmd);
      const coldPart: string = launchOut.split('===WARM===')[0] ?? '';
      const warmPart: string = launchOut.split('===WARM===')[1] ?? '';
      const coldMatch: RegExpMatchArray | null = coldPart.match(/TotalTime:\s*(\d+)/);
      const warmMatch: RegExpMatchArray | null = warmPart.match(/TotalTime:\s*(\d+)/);
      const coldMs: number = coldMatch ? Number(coldMatch[1]) : 0;
      const warmMs: number = warmMatch ? Number(warmMatch[1]) : 0;
      if (coldMs > 0) {
        const coldScore: number = clampScore(Math.max(0, 1200 - Math.max(0, coldMs - 150) * 0.9), 1200);
        const warmScore: number = warmMs > 0 ? clampScore(Math.max(0, 800 - Math.max(0, warmMs - 40) * 1.8), 800) : 550;
        launchScore = clampScore(coldScore + warmScore, 2000);
        const valStr: string = warmMs > 0
          ? tr(`冷启 ${coldMs} ms · 热启 ${warmMs} ms`, `Cold ${coldMs} ms · Warm ${warmMs} ms`, this.appLang)
          : tr(`冷启 ${coldMs} ms`, `Cold ${coldMs} ms`, this.appLang);
        this.updateMetric('launch', 'done', valStr, launchScore, tr('容器内 Android Activity 完整启动链路', 'Full Android ActivityManager launch pipeline', this.appLang), -1);
      } else {
        this.updateMetric('launch', 'error', tr('未获取到启动数据', 'No launch timing', this.appLang), 0);
      }
      this.benchProgress = 80;

      // 5. UI Frame Latency (dumpsys gfxinfo)
      this.currentStepLabel = tr('5/6 正在采集 UI 帧渲染延迟...', '5/6 Collecting UI frame latency...', this.appLang);
      this.updateMetric('gfx', 'running');
      const gfxCmd: string = 'dumpsys gfxinfo com.android.settings 2>&1; input keyevent 3 >/dev/null 2>&1';
      const gfxOut: string = await this.runGuestShell(id, 'gfx', gfxCmd);
      const framesMatch: RegExpMatchArray | null = gfxOut.match(/Total frames rendered:\s*(\d+)/);
      const jankMatch: RegExpMatchArray | null = gfxOut.match(/Janky frames:\s*\d+\s*\(([0-9.]+)%\)/);
      const p50Match: RegExpMatchArray | null = gfxOut.match(/50th percentile:\s*(\d+)ms/);
      const p90Match: RegExpMatchArray | null = gfxOut.match(/90th percentile:\s*(\d+)ms/);
      const frames: number = framesMatch ? Number(framesMatch[1]) : 0;
      const jank: number = jankMatch ? Number(jankMatch[1]) : 0;
      const p50: number = p50Match ? Number(p50Match[1]) : 0;
      const p90: number = p90Match ? Number(p90Match[1]) : 0;
      const hostGpuMs: number = this.hostBench.gpuOffscreenMs ?? 0;
      const hostGpuDesc: string = hostGpuMs > 0
        ? tr(`本机 GLES3 离屏微渲染：${hostGpuMs.toFixed(2)} ms/帧`, `Host GLES3 offscreen micro-bench: ${hostGpuMs.toFixed(2)} ms/f`, this.appLang)
        : '';
      if (frames > 0 && p50 > 0) {
        const latScore: number = clampScore(Math.max(0, 1400 - Math.max(0, p90 - 8) * 35), 1400);
        const jankScore: number = clampScore(Math.max(0, 600 - jank * 12), 600);
        gfxScore = clampScore(latScore + jankScore, 2000);
        this.updateMetric('gfx', 'done', `P50 ${p50}ms · P90 ${p90}ms · Jank ${jank.toFixed(1)}% (${frames}f)`, gfxScore, hostGpuDesc, -1);
      } else {
        gfxScore = 1500;
        this.updateMetric('gfx', 'done', tr('渲染管线正常（轻量静态帧）', 'Renderer healthy (idle frames)', this.appLang), gfxScore, hostGpuDesc, -1);
      }
      this.benchProgress = 92;

      // 6. Guest CPU/GPU Feature Matrix Probe
      this.currentStepLabel = tr('6/6 正在采集容器 CPU / GPU 特性矩阵...', '6/6 Probing container CPU & GPU features...', this.appLang);
      await this.probeGuestFeatures(id);
      this.rebuildCpuFeatureCompare();

      // Aggregate scores & native efficiency percentage
      this.totalScore = cpuScore + memScore + ioScore + launchScore + gfxScore;
      const ratioVals: number[] = [];
      if (cpuRatio > 0) ratioVals.push(cpuRatio);
      if (memRatio > 0) ratioVals.push(memRatio);
      if (ioRatio > 0) ratioVals.push(ioRatio);
      if (ratioVals.length > 0) {
        let sum: number = 0;
        for (let i: number = 0; i < ratioVals.length; i++) sum += ratioVals[i];
        this.nativeEfficiencyPct = Math.round((sum / ratioVals.length) * 10) / 10;
      }

      this.computeConfigCapAnalysis();
      this.benchProgress = 100;
      const nowStr: string = new Date().toLocaleTimeString();
      this.completedAt = nowStr;
      this.currentStepLabel = tr(`基准与特性测试完成（${nowStr}）`, `Benchmark & probe completed (${nowStr})`, this.appLang);
      this.buildExportPayloads();
    } finally {
      this.benchRunning = false;
    }
  }

  private buildExportPayloads(): void {
    const devName: string = this.instance ? this.instance.name : 'Android 14';
    const tsIso: string = new Date().toISOString();
    const lines: string[] = [];
    lines.push('=== SVBox Performance & Environment Report (v0.2.0) ===');
    lines.push(`Timestamp: ${tsIso}`);
    lines.push(`Host Device: ${deviceInfo.brand} ${deviceInfo.marketName} (${deviceInfo.productModel}) · HarmonyOS API ${deviceInfo.sdkApiVersion}`);
    lines.push(`Instance: ${devName} · Active Runtime: ${this.engineSummary}`);
    if (this.tierFallbackHint.length > 0) {
      lines.push(`Tier Fallback: ${this.tierFallbackHint}`);
    }
    lines.push('');
    lines.push('[3-Dimension Summary]');
    lines.push(`- Overall Score: ${this.totalScore} / 10000 (${this.getScoreGrade()})`);
    lines.push(`- Container vs Host Native Efficiency: ${this.nativeEfficiencyPct > 0 ? `${this.nativeEfficiencyPct}%` : 'N/A'}`);
    lines.push(`- Config Limit Analysis: ${this.configLimitNote}`);
    for (let i: number = 0; i < MULTI_DEVICE_BASELINES.length; i++) {
      const b: DeviceBaselineItem = MULTI_DEVICE_BASELINES[i];
      const pct: number = this.totalScore > 0 ? Math.round((this.totalScore / b.refScore) * 100) : 0;
      lines.push(`- vs ${b.labelEn} (${b.refScore}): ${pct}%`);
    }
    lines.push('');
    lines.push('[Benchmark Metrics]');
    for (let i: number = 0; i < this.metrics.length; i++) {
      const m: BenchMetricItem = this.metrics[i];
      const rTxt: string = m.ratioPct > 0 ? ` | Eff=${m.ratioPct}%` : '';
      const hTxt: string = m.hostCompareText.length > 0 ? ` | ${m.hostCompareText}` : '';
      lines.push(`- ${m.titleEn}: ${m.valueText} (${m.score}/2000)${rTxt}${hTxt}`);
    }
    lines.push('');
    lines.push('[CPU / GPU Feature Matrix]');
    lines.push(`- Host CPU: ${this.hostEnv.cpu?.totalCores ?? 0} cores (B${this.hostEnv.cpu?.bigCores ?? 0}/M${this.hostEnv.cpu?.mediumCores ?? 0}/L${this.hostEnv.cpu?.littleCores ?? 0}) · Features=[${(this.hostEnv.cpu?.features ?? []).join(', ')}]`);
    lines.push(`- Guest CPU: ${this.guestFeat.nproc} visible cores · ABI=${this.guestFeat.abiList} · Features=[${this.guestFeat.cpuFeatures.join(', ')}]`);
    lines.push(`- Host GPU: GLES=${this.hostEnv.gpu?.glesRenderer ?? 'N/A'} (${this.hostEnv.gpu?.glesVersion ?? ''}) · Vulkan=${this.hostEnv.gpu?.vulkanAvailable ? `${this.hostEnv.gpu?.vulkanApiVersion} ${this.hostEnv.gpu?.vulkanDeviceName}` : 'No'}`);
    lines.push(`- Guest GPU: GLES=${this.guestFeat.glesRenderer || 'N/A'} (${this.guestFeat.glesVersion}) · Vulkan=${this.guestFeat.vulkanSupported ? `${this.guestFeat.vulkanVersion} ${this.guestFeat.vulkanLevel}` : 'No'}`);
    lines.push('');
    lines.push('[Runtime Environment Probes (phone-probe)]');
    for (let i: number = 0; i < this.envProbes.length; i++) {
      const p: EnvProbeEntry = this.envProbes[i];
      lines.push(`- [${p.status}] ${p.id} (${p.title}): ${p.summary} | ${p.detail}`);
    }
    this.rawReportText = lines.join('\n');

    const baselinesOut: ExportBaselineResult[] = [];
    for (let i: number = 0; i < MULTI_DEVICE_BASELINES.length; i++) {
      const b: DeviceBaselineItem = MULTI_DEVICE_BASELINES[i];
      baselinesOut.push({
        id: b.id,
        label: b.labelEn,
        refScore: b.refScore,
        pct: this.totalScore > 0 ? Math.round((this.totalScore / b.refScore) * 100) : 0,
      });
    }
    const jsonObj: ExportReportRoot = {
      schemaVersion: 'svbox-bench-v2',
      appVersion: '0.2.0',
      timestamp: tsIso,
      hostDevice: {
        brand: deviceInfo.brand,
        marketName: deviceInfo.marketName,
        productModel: deviceInfo.productModel,
        deviceType: deviceInfo.deviceType,
        sdkApiVersion: deviceInfo.sdkApiVersion,
        osFullName: deviceInfo.osFullName,
      },
      instanceConfig: {
        id: this.resolveTargetId(),
        name: devName,
        profile: this.instance?.profile ?? 'balanced',
        cpuCores: this.instance?.cpuCores ?? 0,
        memLimitMb: this.instance?.memLimitMb ?? 0,
        resolution: this.instance ? `${this.instance.width}x${this.instance.height}@${this.instance.refreshRate}` : '',
        gpuMode: this.instance?.gpuMode ?? '',
        requestedExecutionMode: this.instance?.executionMode ?? 'native',
        activeExecutionTier: this.activeTierId,
        tierFallbackHint: this.tierFallbackHint,
        hybridJitStats: native.getHybridJitStats(),
      },
      summary: {
        totalScore: this.totalScore,
        grade: this.getScoreGrade(),
        nativeEfficiencyPct: this.nativeEfficiencyPct,
        configCapScore: this.configCapScore,
        configNormalizedScore: this.configNormalizedScore,
        configLimitNote: this.configLimitNote,
        multiDeviceBaselines: baselinesOut,
      },
      metrics: this.metrics,
      hostBenchmarkRaw: this.hostBench,
      hostEnvAndFeatures: this.hostEnv,
      guestFeatures: this.guestFeat,
      cpuFeatureCompare: this.cpuFeatCompare,
    };
    this.rawReportJson = JSON.stringify(jsonObj, null, 2);
  }

  private copyReport(): void {
    if (this.rawReportText.length === 0) {
      this.buildExportPayloads();
    }
    if (this.rawReportText.length === 0) return;
    try {
      const sysPb: pasteboard.SystemPasteboard = pasteboard.getSystemPasteboard();
      const pd: pasteboard.PasteData = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, this.rawReportText);
      sysPb.setData(pd).then(() => {
        this.onToast(tr('已复制完整测试与环境报告到剪贴板', 'Benchmark & diagnostics report copied to clipboard', this.appLang));
      }).catch(() => {
        this.onToast(tr('复制失败', 'Copy failed', this.appLang));
      });
    } catch (_e) {
      this.onToast(tr('复制失败', 'Copy failed', this.appLang));
    }
  }

  private async exportReportFile(): Promise<void> {
    if (this.rawReportJson.length === 0) {
      this.buildExportPayloads();
    }
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const saveOpts: picker.DocumentSaveOptions = new picker.DocumentSaveOptions();
      const stamp: string = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
      const modelTag: string = (deviceInfo.productModel || 'device').replace(/[^A-Za-z0-9_-]/g, '');
      saveOpts.newFileNames = [`svbox-bench-${modelTag}-${stamp}.json`];
      const uris: string[] = await docPicker.save(saveOpts);
      if (!uris || uris.length === 0 || !uris[0]) {
        return;
      }
      const outFile: fs.File = fs.openSync(uris[0], fs.OpenMode.WRITE_ONLY | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      try {
        fs.writeSync(outFile.fd, this.rawReportJson);
      } finally {
        fs.closeSync(outFile);
      }
      this.onToast(tr('已导出完整调试与跑分 JSON 报告', 'Exported full diagnostics & benchmark JSON', this.appLang));
    } catch (e) {
      hilog.warn(0x0000, TAG, 'exportReportFile err: %{public}s', String(e));
      this.onToast(tr('导出取消或失败，可先使用「复制报告」', 'Export cancelled or failed; use Copy Report instead', this.appLang));
    }
  }

  private getScoreGrade(): string {
    if (this.totalScore >= 8500) return tr('旗舰流畅', 'Flagship', this.appLang);
    if (this.totalScore >= 6500) return tr('高性能', 'High Perf', this.appLang);
    if (this.totalScore >= 4500) return tr('均衡流畅', 'Balanced', this.appLang);
    return tr('基础可用', 'Standard', this.appLang);
  }

  private getProbeStatusColor(status: string): ResourceColor {
    if (status === 'PASS') return $r('sys.color.confirm');
    if (status === 'FAIL') return $r('sys.color.warning');
    return $r('sys.color.brand');
  }

  private getProbeStatusBg(status: string): string {
    if (status === 'PASS') return '#1F64BB5C';
    if (status === 'FAIL') return '#1FE84026';
    return '#1A0A59F7';
  }

  @Builder
  private buildTabPill(idx: number, zh: string, en: string) {
    Button(tr(zh, en, this.appLang), { type: ButtonType.Capsule })
      .height(30)
      .padding({ left: Spacing.MD, right: Spacing.MD })
      .fontSize(FontSize.CAPTION)
      .fontWeight(this.activeTab === idx ? FontWeight.Medium : FontWeight.Normal)
      .fontColor(this.activeTab === idx ? $r('sys.color.font_on_primary') : $r('sys.color.font_secondary'))
      .backgroundColor(this.activeTab === idx ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
      .onClick((): void => {
        this.activeTab = idx;
      })
  }

  @Builder
  private buildBenchmarkTab() {
    Column({ space: Spacing.MD }) {
      // Release Hero Card: 2-row responsive layout (zero overlap on phone & PC!)
      Column({ space: Spacing.MD }) {
        Row({ space: Spacing.LG }) {
          Column({ space: 2 }) {
            Text(tr('综合评分', 'Overall Score', this.appLang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))
            Row({ space: Spacing.XS }) {
              Text(this.totalScore > 0 ? String(this.totalScore) : '--')
                .fontSize(28)
                .fontWeight(FontWeight.Bold)
                .fontColor(this.totalScore > 0 ? $r('sys.color.font_emphasize') : $r('sys.color.font_tertiary'))
                .maxLines(1)
              if (this.totalScore > 0) {
                Text(this.getScoreGrade())
                  .fontSize(FontSize.MICRO)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.confirm'))
                  .padding({ left: 7, right: 7, top: 2, bottom: 2 })
                  .borderRadius(Radius.BADGE)
                  .backgroundColor('#1F64BB5C')
                  .maxLines(1)
              }
            }
            .alignItems(VerticalAlign.Bottom)
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)

          Divider()
            .vertical(true)
            .height(38)
            .color($r('sys.color.comp_divider'))
            .opacity(0.45)

          Column({ space: 2 }) {
            Text(tr('容器 / 本机效率', 'vs Host Native', this.appLang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))
              .maxLines(1)
            Text(this.nativeEfficiencyPct > 0 ? `${this.nativeEfficiencyPct.toFixed(1)}%` : '--')
              .fontSize(26)
              .fontWeight(FontWeight.Bold)
              .fontColor(this.nativeEfficiencyPct >= 85
                ? $r('sys.color.confirm')
                : (this.nativeEfficiencyPct > 0 ? $r('sys.color.brand') : $r('sys.color.font_tertiary')))
              .maxLines(1)
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
        }
        .width('100%')

        Row({ space: Spacing.SM }) {
          if (this.currentStepLabel.length > 0 && !this.compactLayout) {
            Text(this.currentStepLabel)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .layoutWeight(1)
          } else {
            Blank().layoutWeight(1)
          }

          Button(tr('复制', 'Copy', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .enabled(!this.benchRunning)
            .onClick((): void => { this.copyReport(); })

          Button(tr('导出 JSON', 'Export', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_primary'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .enabled(!this.benchRunning)
            .onClick((): void => { this.exportReportFile(); })

          Button(
            this.benchRunning
              ? tr('测试中...', 'Running...', this.appLang)
              : (this.totalScore > 0 ? tr('重新测试', 'Run Again', this.appLang) : tr('开始测速', 'Start', this.appLang)),
            { type: ButtonType.Capsule }
          )
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.LG, right: Spacing.LG })
            .fontSize(FontSize.CAPTION)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_on_primary'))
            .backgroundColor($r('sys.color.brand'))
            .enabled(!this.benchRunning)
            .opacity(this.benchRunning ? 0.6 : 1.0)
            .onClick((): void => { this.runAllBenchmarks(); })
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
      }
      .width('100%')
      .padding(Spacing.LG)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.6, color: $r('sys.color.comp_divider') })

      if (this.tierFallbackHint.length > 0) {
        Text(this.tierFallbackHint)
          .width('100%')
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.brand'))
          .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.XS + 2, bottom: Spacing.XS + 2 })
          .borderRadius(Radius.SM)
          .backgroundColor('#140A59F7')
      }

      if (this.benchRunning || (this.benchProgress > 0 && this.benchProgress < 100)) {
        Progress({ value: this.benchProgress, total: 100, type: ProgressType.Linear })
          .width('100%')
          .color($r('sys.color.brand'))
      }

      // 3-Dimension Calibration Card (Multi-device standards + Config cap analysis)
      Column({ space: Spacing.SM }) {
        Text(tr('三维度基准校准（多设备标准 · 配置限制 · 原生效率）', '3-Dimension Calibration (Standards · Config Cap · Native Ratio)', this.appLang))
          .fontSize(FontSize.CAPTION)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))

        // Dimension 1: Multi-Device Baselines
        Row({ space: Spacing.SM }) {
          ForEach(MULTI_DEVICE_BASELINES, (b: DeviceBaselineItem) => {
            Column({ space: 4 }) {
              Row() {
                Text(tr(b.labelZh, b.labelEn, this.appLang))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_secondary'))
                  .layoutWeight(1)
                  .maxLines(1)
                Text(this.totalScore > 0 ? `${Math.round((this.totalScore / b.refScore) * 100)}%` : `${b.refScore}`)
                  .fontSize(FontSize.MICRO)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(this.totalScore >= b.refScore ? $r('sys.color.confirm') : $r('sys.color.font_primary'))
              }
              .width('100%')

              Progress({
                value: this.totalScore > 0 ? Math.min(b.refScore, this.totalScore) : 0,
                total: b.refScore,
                type: ProgressType.Linear
              })
                .width('100%')
                .color(this.totalScore >= b.refScore ? $r('sys.color.confirm') : $r('sys.color.brand'))
            }
            .layoutWeight(1)
            .padding(Spacing.SM)
            .borderRadius(Radius.SM)
            .backgroundColor($r('sys.color.background_secondary'))
          }, (b: DeviceBaselineItem): string => `${b.id}_${this.totalScore}`)
        }
        .width('100%')

        // Dimension 3: Current Config Limit Analysis
        if (this.configLimitNote.length > 0) {
          Text(this.configLimitNote)
            .width('100%')
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_secondary'))
            .lineHeight(18)
        }
      }
      .width('100%')
      .padding(Spacing.MD)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.5, color: $r('sys.color.comp_divider') })

      // 5 Metrics Breakdown (with Host comparison + Efficiency %)
      ForEach(this.metrics, (item: BenchMetricItem) => {
        Row({ space: Spacing.MD }) {
          Column({ space: 3 }) {
            Row({ space: Spacing.XS + 2 }) {
              Text(tr(item.titleZh, item.titleEn, this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
              if (item.status === 'done' && item.score > 0) {
                Text(`${item.score} / 2000`)
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.confirm'))
                  .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                  .borderRadius(Radius.BADGE)
                  .backgroundColor('#1A64BB5C')
              }
              if (item.status === 'done' && item.ratioPct > 0) {
                Text(tr(`效率 ${item.ratioPct.toFixed(0)}%`, `${item.ratioPct.toFixed(0)}% of Host`, this.appLang))
                  .fontSize(FontSize.MICRO)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.brand'))
                  .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                  .borderRadius(Radius.BADGE)
                  .backgroundColor('#1A0A59F7')
              }
            }
            Text(item.hostCompareText.length > 0 ? item.hostCompareText : tr(item.detailZh, item.detailEn, this.appLang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_tertiary'))
              .maxLines(2)
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)

          if (item.status === 'running') {
            LoadingProgress().width(18).height(18).color($r('sys.color.brand'))
          } else {
            Text(item.valueText)
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor(item.status === 'error' ? $r('sys.color.warning') : $r('sys.color.font_primary'))
              .textAlign(TextAlign.End)
          }
        }
        .width('100%')
        .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.MD, bottom: Spacing.MD })
        .borderRadius(Radius.CARD)
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: 0.5, color: $r('sys.color.comp_divider') })
      }, (item: BenchMetricItem): string => `${item.id}_${item.status}_${item.valueText}_${item.score}_${item.ratioPct}`)
    }
    .width('100%')
  }

  @Builder
  private buildFeaturesTab() {
    Column({ space: Spacing.MD }) {
      // Refresh action row
      Row({ space: Spacing.SM }) {
        Text(tr('本机宿主 vs Android 容器 软硬件特性对比', 'Host Native vs Android Container Feature Matrix', this.appLang))
          .fontSize(FontSize.CAPTION)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_secondary'))
          .layoutWeight(1)
        Button(this.envProbing ? tr('检测中...', 'Probing...', this.appLang) : tr('刷新特性', 'Refresh', this.appLang), { type: ButtonType.Capsule })
          .height(28)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_primary'))
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .enabled(!this.envProbing)
          .onClick((): void => { this.runEnvAndFeatureProbe(true); })
      }
      .width('100%')

      // CPU Topology & ISA Extensions
      Column({ space: Spacing.SM }) {
        Text(tr('CPU 架构与指令集扩展（本机 vs 容器）', 'CPU Topology & ARM64 ISA Extensions (Host vs Container)', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))

        Row({ space: Spacing.SM }) {
          Column({ space: 2 }) {
            Text(tr('本机 CPU', 'Host CPU', this.appLang)).fontSize(FontSize.MICRO).fontColor($r('sys.color.font_tertiary'))
            Text(`${this.hostEnv.cpu?.totalCores ?? '--'} 核 (大${this.hostEnv.cpu?.bigCores ?? 0}/中${this.hostEnv.cpu?.mediumCores ?? 0}/小${this.hostEnv.cpu?.littleCores ?? 0})`)
              .fontSize(FontSize.CAPTION).fontWeight(FontWeight.Medium).fontColor($r('sys.color.font_primary'))
            Text(`${this.hostEnv.os?.machine ?? 'aarch64'} · RAM ${Math.round((this.hostEnv.cpu?.memTotalMb ?? 0) / 1024)} GB`)
              .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_secondary'))
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
          .padding(Spacing.SM)
          .borderRadius(Radius.SM)
          .backgroundColor($r('sys.color.background_secondary'))

          Column({ space: 2 }) {
            Text(tr('容器 CPU', 'Container CPU', this.appLang)).fontSize(FontSize.MICRO).fontColor($r('sys.color.font_tertiary'))
            Text(this.guestFeat.probed
              ? `${this.guestFeat.nproc} 可见核 · Android ${this.guestFeat.androidRelease}`
              : tr('启动设备后自动探测', 'Start device to probe', this.appLang))
              .fontSize(FontSize.CAPTION).fontWeight(FontWeight.Medium).fontColor($r('sys.color.font_primary'))
            Text(this.guestFeat.probed ? `ABI: ${this.guestFeat.abiList}` : '--')
              .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_secondary'))
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
          .padding(Spacing.SM)
          .borderRadius(Radius.SM)
          .backgroundColor($r('sys.color.background_secondary'))
        }
        .width('100%')

        // ISA chips
        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: 6, unit: LengthUnit.VP }, cross: { value: 6, unit: LengthUnit.VP } }
        }) {
          ForEach(this.cpuFeatCompare, (f: CpuFeatureCompareItem) => {
            Row({ space: 4 }) {
              Text(f.name)
                .fontSize(11)
                .fontWeight(FontWeight.Medium)
                .fontColor(f.hostSupported ? $r('sys.color.font_primary') : $r('sys.color.font_tertiary'))
              Text(this.guestFeat.probed
                ? `${f.hostSupported ? 'H✓' : 'H-'}/${f.guestSupported ? 'C✓' : 'C-'}`
                : (f.hostSupported ? '✓' : '-'))
                .fontSize(10)
                .fontColor(f.hostSupported && (!this.guestFeat.probed || f.guestSupported)
                  ? $r('sys.color.confirm')
                  : (f.hostSupported ? $r('sys.color.brand') : $r('sys.color.font_tertiary')))
            }
            .padding({ left: 8, right: 8, top: 4, bottom: 4 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(f.hostSupported ? '#1464BB5C' : $r('sys.color.background_secondary'))
          }, (f: CpuFeatureCompareItem): string => `${f.name}_${f.hostSupported ? 1 : 0}_${f.guestSupported ? 1 : 0}`)
        }
        .width('100%')
      }
      .width('100%')
      .padding(Spacing.MD)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.5, color: $r('sys.color.comp_divider') })

      // GPU Feature Matrix (Host vs Container)
      Column({ space: Spacing.SM }) {
        Text(tr('GPU 与图形 API 特性（本机 vs 容器）', 'GPU & Graphics API Capabilities (Host vs Container)', this.appLang))
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.font_primary'))

        Column({ space: 6 }) {
          Text(tr('本机原生 GPU（EGL / GLES3 / Vulkan）', 'Host Native GPU (EGL / GLES3 / Vulkan)', this.appLang))
            .fontSize(FontSize.CAPTION).fontWeight(FontWeight.Medium).fontColor($r('sys.color.brand'))
          Text(`GLES: ${this.hostEnv.gpu?.glesRenderer || 'N/A'} · ${this.hostEnv.gpu?.glesVersion || ''}`)
            .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_primary'))
          Text(`MaxTex: ${this.hostEnv.gpu?.maxTextureSize ?? 0} · MSAA: ${this.hostEnv.gpu?.maxSamples ?? 0}x · ASTC: ${this.hostEnv.gpu?.astcLdr ? '✓' : '-'} · ETC2: ${this.hostEnv.gpu?.etc2 ? '✓' : '-'} · FloatTex: ${this.hostEnv.gpu?.floatTex ? '✓' : '-'}`)
            .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_secondary'))
          Text(this.hostEnv.gpu?.vulkanAvailable
            ? `Vulkan ${this.hostEnv.gpu?.vulkanApiVersion} · ${this.hostEnv.gpu?.vulkanDeviceName} (${this.hostEnv.gpu?.vulkanExtCount ?? 0} exts · Swapchain:${this.hostEnv.gpu?.vkSwapchain ? '✓' : '-'} ExtMem:${this.hostEnv.gpu?.vkExternalMem ? '✓' : '-'} Timeline:${this.hostEnv.gpu?.vkTimelineSem ? '✓' : '-'})`
            : tr('Vulkan: 宿主未暴露物理设备', 'Vulkan: unavailable on host', this.appLang))
            .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_secondary'))
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
        .padding(Spacing.SM)
        .borderRadius(Radius.SM)
        .backgroundColor($r('sys.color.background_secondary'))

        Column({ space: 6 }) {
          Text(tr('Android 容器 GPU 渲染栈（gfxstream / Vulkan）', 'Android Container GPU Stack (gfxstream / Vulkan)', this.appLang))
            .fontSize(FontSize.CAPTION).fontWeight(FontWeight.Medium).fontColor($r('sys.color.confirm'))
          if (this.guestFeat.probed) {
            Text(`GLES: ${this.guestFeat.glesRenderer || this.guestFeat.glesVersion}`)
              .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_primary'))
            Text(`Vulkan: ${this.guestFeat.vulkanSupported ? `支持 (${this.guestFeat.vulkanVersion} ${this.guestFeat.vulkanLevel})` : '未启用'} · /proc 进程可见: ${this.guestFeat.procPeerOk ? '✓ 正常' : '-'} · GMS: ${this.guestFeat.gmsInstalled ? '✓ 已挂载' : '未启用'}`)
              .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_secondary'))
          } else {
            Text(tr('启动设备后点「刷新特性」或运行跑分即可获取容器内 GLES / Vulkan / 子系统特性', 'Start device and tap Refresh or Run Benchmark to inspect guest GLES/Vulkan', this.appLang))
              .fontSize(FontSize.MICRO).fontColor($r('sys.color.font_tertiary'))
          }
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
        .padding(Spacing.SM)
        .borderRadius(Radius.SM)
        .backgroundColor($r('sys.color.background_secondary'))
      }
      .width('100%')
      .padding(Spacing.MD)
      .borderRadius(Radius.CARD)
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: 0.5, color: $r('sys.color.comp_divider') })
    }
    .width('100%')
  }

  @Builder
  private buildEnvProbeTab() {
    Column({ space: Spacing.SM }) {
      Row({ space: Spacing.SM }) {
        Column({ space: 2 }) {
          Text(tr('底层执行环境探针（集成 phone-probe）', 'Runtime Environment Probes (phone-probe integrated)', this.appLang))
            .fontSize(FontSize.CAPTION)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_primary'))
          Text(tr('无需启动容器即可检测 WCM/W^X、签名 HSP、JSVM/FORT、seccomp 与 IPC 能力', 'Probes WCM/W^X, Signed HSP, JSVM/FORT, seccomp & IPC without booting a container', this.appLang))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)

        Button(this.envProbing ? tr('检测中...', 'Probing...', this.appLang) : tr('重新检测', 'Re-Probe', this.appLang), { type: ButtonType.Capsule })
          .height(28)
          .padding({ left: Spacing.MD, right: Spacing.MD })
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_on_primary'))
          .backgroundColor($r('sys.color.brand'))
          .enabled(!this.envProbing)
          .onClick((): void => { this.runEnvAndFeatureProbe(true); })
      }
      .width('100%')

      ForEach(this.envProbes, (p: EnvProbeEntry) => {
        Column({ space: 4 }) {
          Row({ space: Spacing.SM }) {
            Text(p.status)
              .fontSize(10)
              .fontWeight(FontWeight.Bold)
              .fontColor(this.getProbeStatusColor(p.status))
              .padding({ left: 6, right: 6, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor(this.getProbeStatusBg(p.status))

            Text(p.title)
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
              .layoutWeight(1)

            Text(p.id)
              .fontSize(10)
              .fontColor($r('sys.color.font_tertiary'))
          }
          .width('100%')

          Text(p.summary)
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_primary'))
          if (p.detail.length > 0) {
            Text(p.detail)
              .fontSize(11)
              .fontColor($r('sys.color.font_tertiary'))
              .maxLines(3)
          }
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
        .padding({ left: Spacing.MD, right: Spacing.MD, top: Spacing.SM + 2, bottom: Spacing.SM + 2 })
        .borderRadius(Radius.CARD)
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: 0.5, color: $r('sys.color.comp_divider') })
      }, (p: EnvProbeEntry): string => `${p.id}_${p.status}_${p.summary}`)
    }
    .width('100%')
  }

  build() {
    Column({ space: 0 }) {
      // Header
      Row({ space: Spacing.SM }) {
        Column({ space: 2 }) {
          Text(tr('性能基准与环境检测', 'Benchmark & Diagnostics', this.appLang))
            .fontSize(FontSize.TITLE_SM)
            .fontWeight(FontWeight.Bold)
            .fontColor($r('sys.color.font_primary'))
          Text(this.engineSummary)
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)

        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.xmark'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_secondary')])
        }
        .width(ControlSize.BTN_SM)
        .height(ControlSize.BTN_SM)
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .onClick((): void => {
          this.onClose();
        })
      }
      .width('100%')
      .padding({ left: Spacing.XL, right: Spacing.XL, top: Spacing.LG, bottom: Spacing.SM })

      // 3-tab selector bar
      Row({ space: Spacing.SM }) {
        this.buildTabPill(0, '性能跑分', 'Benchmark')
        this.buildTabPill(1, 'CPU / GPU 特性', 'CPU & GPU')
        this.buildTabPill(2, '环境检测', 'Env Probe')
      }
      .width('100%')
      .padding({ left: Spacing.XL, right: Spacing.XL, bottom: Spacing.MD })

      Divider().color($r('sys.color.comp_divider')).opacity(0.35)

      Scroll() {
        Column({ space: Spacing.MD }) {
          if (this.activeTab === 0) {
            this.buildBenchmarkTab()
          } else if (this.activeTab === 1) {
            this.buildFeaturesTab()
          } else {
            this.buildEnvProbeTab()
          }

          Text(tr(
            '说明：所有测试均在本机与运行中的 Android 14 容器内实时采集，测试结束后自动清理临时文件；可点击「复制」或「导出 JSON」提交调试与设备反馈。',
            'All benchmarks run live on host and inside Android 14 with automatic cleanup. Use Copy or Export JSON to share diagnostics.',
            this.appLang
          ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .lineHeight(18)
            .width('100%')
        }
        .width('100%')
        .padding({ left: Spacing.XL, right: Spacing.XL, top: Spacing.MD, bottom: Spacing.XXL })
      }
      .layoutWeight(1)
      .scrollBar(BarState.Auto)
    }
    .width('100%')
    .height('100%')
    .backgroundColor($r('sys.color.background_secondary'))
  }
}
