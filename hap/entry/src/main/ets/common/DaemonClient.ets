import native, { DaemonStartConfig } from 'libentry.so';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { DeviceInstance, GlobalSettings, instanceManager } from '../model/InstanceModel';
import { syncExtraMountsConfig } from './ExtraMountsHelper';
import { tr } from './I18n';
import { activatePersistedFolders } from './UserDirHelper';

const TAG: string = 'SvboxDaemonClient';

export interface DaemonRuntimeStatus {
  instanceId: string;
  pid: number;
  running: boolean;
  paused: boolean;
  wmAgentReady: boolean;
  frames: number;
  fps: number;
  width: number;
  height: number;
  refreshRate: number;
  guestRotation: number;
  gpuMode: string;
  gpuRenderer: string;
  status: string;
  cpuset: string;
  muted: boolean;
  activeProcs: number;
  containerRssMb: number;
  hostRssMb: number;
  graphicsMemMb: number;
  systemCpu: number;
  appCpu: number;
  executionTier?: string;
  executionTierLabel?: string;
  executionTierDetail?: string;
}

export function emptyDaemonStatus(instanceId: string): DaemonRuntimeStatus {
  return {
    instanceId,
    pid: 0,
    running: false,
    paused: false,
    wmAgentReady: false,
    frames: 0,
    fps: 0,
    width: 720,
    height: 1280,
    refreshRate: 60,
    guestRotation: 0,
    gpuMode: 'vulkan',
    gpuRenderer: '',
    status: tr('已停止', 'Stopped'),
    cpuset: '',
    muted: false,
    activeProcs: 0,
    containerRssMb: 0,
    hostRssMb: 0,
    graphicsMemMb: 0,
    systemCpu: 0,
    appCpu: 0,
    executionTier: '',
    executionTierLabel: '',
    executionTierDetail: '',
  };
}

export function daemonXComponentId(instanceId: string, slot: number = 0): string {
  const id: string = instanceId.length > 0 ? instanceId : 'inst_0';
  return `svbox_inst_${id}__slot_${slot}`;
}

class DaemonClientService {
  private startingIds: Set<string> = new Set<string>();

  isStarting(instanceId: string): boolean {
    return this.startingIds.has(instanceId);
  }

  isRunning(instanceId: string): boolean {
    try {
      return native.daemonIsRunning(instanceId);
    } catch (_e) {
      return false;
    }
  }

  async startForInstance(
    inst: DeviceInstance,
    sandboxTempDir: string,
    svboxPath: string,
    androidDir: string,
    bootMode: string = 'full',
    overrideW?: number,
    overrideH?: number
  ): Promise<string> {
    if (this.isRunning(inst.id)) {
      return tr('已在运行', 'Already running');
    }
    if (this.startingIds.has(inst.id)) {
      return tr('启动中', 'Starting');
    }
    this.startingIds.add(inst.id);
    try {
      const filesDir: string = AppStorage.get<string>('sandboxFilesDir') ?? '/data/storage/el2/base/haps/entry/files';
      const freshInst: DeviceInstance = instanceManager.getFreshById(filesDir, inst.id) ?? inst;
      try {
        const gs: GlobalSettings = instanceManager.getGlobalSettings(filesDir);
        if (gs.customMounts && gs.customMounts.length > 0) {
          await activatePersistedFolders(gs.customMounts);
        }
        syncExtraMountsConfig(filesDir, gs);
      } catch (_me) {
      }
      const cfg: DaemonStartConfig = {
        instanceId: freshInst.id,
        dataSubdir: freshInst.dataSubdir,
        dpi: freshInst.dpi,
        enableAudio: freshInst.enableAudio,
        enableRoot: freshInst.enableRoot,
        deviceBrand: freshInst.deviceBrand,
        deviceModel: freshInst.deviceModel,
        adbPort: freshInst.adbPort,
        enableGms: freshInst.enableGms,
        gmsMode: freshInst.gmsMode,
        baseImageId: freshInst.baseImageId,
        useSharedApps: freshInst.useSharedApps,
        profile: freshInst.profile,
        customCpuset: '',
        memLimitMb: freshInst.memLimitMb,
        diskLimitGb: freshInst.diskLimitGb,
        cpuCores: freshInst.cpuCores,
        gpuMode: freshInst.gpuMode,
        syscallMode: freshInst.syscallMode || 'adaptive',
        arm32TranslatorMode: freshInst.arm32TranslatorMode || 'auto',
        executionMode: freshInst.executionMode || 'native',
        refreshRate: freshInst.refreshRate,
        sandboxTempDir,
        svboxPath,
        androidDir,
        bootMode,
        width: (overrideW && overrideW > 0) ? overrideW : freshInst.width,
        height: (overrideH && overrideH > 0) ? overrideH : freshInst.height,
      };
      const res: string = await native.daemonStartAsync(cfg);
      hilog.info(0x0000, TAG, 'daemonStartAsync(%{public}s) -> %{public}s', inst.id, res);
      return res;
    } finally {
      this.startingIds.delete(inst.id);
    }
  }

  async stopInstance(instanceId: string): Promise<string> {
    this.removeFromWall(instanceId);
    this.removeFromStandalone(instanceId);
    try {
      return await native.daemonStopAsync(instanceId);
    } catch (e) {
      hilog.warn(0x0000, TAG, 'daemonStopAsync(%{public}s) err: %{public}s', instanceId, String(e));
      return String(e);
    }
  }

  getStatus(instanceId: string, syncTelemetry: boolean = false): DaemonRuntimeStatus {
    try {
      const raw: string = native.daemonGetStatus(instanceId, syncTelemetry);
      if (raw && raw.length > 2) {
        const parsed = JSON.parse(raw) as Partial<DaemonRuntimeStatus>;
        const base: DaemonRuntimeStatus = emptyDaemonStatus(instanceId);
        return {
          instanceId: parsed.instanceId ?? base.instanceId,
          pid: parsed.pid ?? 0,
          running: Boolean(parsed.running),
          paused: Boolean(parsed.paused),
          wmAgentReady: Boolean(parsed.wmAgentReady),
          frames: parsed.frames ?? 0,
          fps: parsed.fps ?? 0,
          width: parsed.width ?? base.width,
          height: parsed.height ?? base.height,
          refreshRate: parsed.refreshRate ?? base.refreshRate,
          guestRotation: parsed.guestRotation ?? 0,
          gpuMode: parsed.gpuMode ?? base.gpuMode,
          gpuRenderer: parsed.gpuRenderer ?? '',
          status: parsed.status ?? base.status,
          cpuset: parsed.cpuset ?? '',
          muted: Boolean(parsed.muted),
          activeProcs: parsed.activeProcs ?? 0,
          containerRssMb: parsed.containerRssMb ?? 0,
          hostRssMb: parsed.hostRssMb ?? 0,
          graphicsMemMb: parsed.graphicsMemMb ?? 0,
          systemCpu: parsed.systemCpu ?? 0,
          appCpu: parsed.appCpu ?? 0,
          executionTier: parsed.executionTier ?? '',
          executionTierLabel: parsed.executionTierLabel ?? '',
          executionTierDetail: parsed.executionTierDetail ?? '',
        };
      }
    } catch (_e) {
    }
    return emptyDaemonStatus(instanceId);
  }

  listRunning(): DaemonRuntimeStatus[] {
    try {
      const raw: string = native.daemonListRunning();
      if (raw && raw.startsWith('[')) {
        const arr = JSON.parse(raw) as DaemonRuntimeStatus[];
        if (Array.isArray(arr)) {
          return arr.filter((s: DaemonRuntimeStatus) => s && s.running);
        }
      }
    } catch (_e) {
    }
    return [];
  }

  // ---- Shared reactive display host tracking across EntryAbility / EmulatorWindowAbility ----

  getWallInstanceIds(): string[] {
    const cur: string[] | undefined = AppStorage.get<string[]>('wallInstanceIds');
    return cur ? cur.slice() : [];
  }

  isInWall(instanceId: string): boolean {
    return this.getWallInstanceIds().indexOf(instanceId) >= 0;
  }

  addToWall(instanceId: string): void {
    const cur: string[] = this.getWallInstanceIds();
    if (cur.indexOf(instanceId) < 0) {
      cur.push(instanceId);
      AppStorage.setOrCreate<string[]>('wallInstanceIds', cur);
    }
    this.removeFromStandalone(instanceId);
  }

  removeFromWall(instanceId: string): void {
    const cur: string[] = this.getWallInstanceIds();
    const next: string[] = cur.filter((id: string) => id !== instanceId);
    if (next.length !== cur.length) {
      AppStorage.setOrCreate<string[]>('wallInstanceIds', next);
    }
  }

  getStandaloneInstanceIds(): string[] {
    const cur: string[] | undefined = AppStorage.get<string[]>('standaloneInstanceIds');
    return cur ? cur.slice() : [];
  }

  isInStandalone(instanceId: string): boolean {
    return this.getStandaloneInstanceIds().indexOf(instanceId) >= 0;
  }

  addToStandalone(instanceId: string): void {
    this.removeFromWall(instanceId);
    const cur: string[] = this.getStandaloneInstanceIds();
    if (cur.indexOf(instanceId) < 0) {
      cur.push(instanceId);
      AppStorage.setOrCreate<string[]>('standaloneInstanceIds', cur);
    }
  }

  removeFromStandalone(instanceId: string): void {
    const cur: string[] = this.getStandaloneInstanceIds();
    const next: string[] = cur.filter((id: string) => id !== instanceId);
    if (next.length !== cur.length) {
      AppStorage.setOrCreate<string[]>('standaloneInstanceIds', next);
    }
  }
}

export const daemonClient: DaemonClientService = new DaemonClientService();
