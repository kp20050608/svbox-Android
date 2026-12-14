import { AbilityConstant, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { display, window } from '@kit.ArkUI';
import { image } from '@kit.ImageKit';
import native from 'libentry.so';
import { applyImmersiveDecor, updateDecorButtonTheme } from '../common/WindowHelper';
import { isPcDevice } from '../common/DeviceProfile';
import { initAppLang } from '../common/I18n';
import { StatusBarTray } from '../common/StatusBarTray';
import { activatePersistedFolders, requestClipboardPermission, requestPublicDirPermissions } from '../common/UserDirHelper';
import {
  handleIncomingHarmonyShare,
  registerActiveBridgeContext,
  registerPrimaryBridgeContext
} from '../common/ShareAndSafBridge';
import { GlobalSettings, instanceManager } from '../model/InstanceModel';

const TAG = 'SvboxAndroid';

export default class EntryAbility extends UIAbility {
  private mainWindow: window.Window | undefined = undefined;
  private launchSeq: number = 0;

  private updateAvoidArea(win: window.Window): void {
    try {
      const uiCtx = win.getUIContext();
      const sysArea: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const navArea: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const topVp: number = uiCtx.px2vp(sysArea.topRect.height);
      const bottomVp: number = uiCtx.px2vp(Math.max(sysArea.bottomRect.height, navArea.bottomRect.height));
      AppStorage.setOrCreate<number>('safeTopVp', topVp > 0 ? Math.ceil(topVp) : 0);
      AppStorage.setOrCreate<number>('safeBottomVp', bottomVp > 0 ? Math.ceil(bottomVp) : 0);
    } catch (_e) {
    }
  }

  private updateWindowMetrics(win: window.Window): void {
    try {
      const props: window.WindowProperties = win.getWindowProperties();
      const uiCtx = win.getUIContext();
      const wVp: number = uiCtx.px2vp(props.windowRect.width);
      const hVp: number = uiCtx.px2vp(props.windowRect.height);
      if (wVp > 0) AppStorage.setOrCreate<number>('winWidthVp', Math.round(wVp));
      if (hVp > 0) AppStorage.setOrCreate<number>('winHeightVp', Math.round(hVp));
    } catch (_e) {
    }
  }

  private updateDisplayMetrics(): void {
    try {
      const defDisp: display.Display = display.getDefaultDisplaySync();
      if (defDisp.width > 0 && defDisp.height > 0) {
        AppStorage.setOrCreate<number>('nativeScreenW', defDisp.width);
        AppStorage.setOrCreate<number>('nativeScreenH', defDisp.height);
      }
      if (display.isFoldable()) {
        const st: display.FoldStatus = display.getFoldStatus();
        AppStorage.setOrCreate<number>('foldStatus', st);
      }
    } catch (_e) {
    }
  }

  private applyWant(want: Want, isNewWant: boolean): void {
    if (want && want.action === 'ohos.want.action.sendData') {
      handleIncomingHarmonyShare(this.context, this.context.filesDir, want).catch(() => {});
      return;
    }
    const rawAuto: Object | undefined = want.parameters ? want.parameters['autoStart'] : undefined;
    const rawUiMode: Object | undefined = want.parameters ? want.parameters['uiMode'] : undefined;
    const rawGpu: Object | undefined = want.parameters ? want.parameters['gpuMode'] : undefined;
    const rawRes: Object | undefined = want.parameters ? want.parameters['resolution'] : undefined;
    const rawHz: Object | undefined = want.parameters ? want.parameters['refreshRate'] : undefined;
    const rawSetHz: Object | undefined = want.parameters ? want.parameters['setRefreshRate'] : undefined;
    const rawSnap: Object | undefined = want.parameters ? want.parameters['snapPath'] : undefined;
    const rawCmd: Object | undefined = want.parameters ? want.parameters['guestCmd'] : undefined;
    const rawCmdOut: Object | undefined = want.parameters ? want.parameters['guestCmdOut'] : undefined;
    const rawDump: Object | undefined = want.parameters ? want.parameters['dumpProcs'] : undefined;
    const rawTap: Object | undefined = want.parameters ? want.parameters['injectTap'] : undefined;
    const rawRoot: Object | undefined = want.parameters ? want.parameters['enableRoot'] : undefined;
    const rawSyscall: Object | undefined = want.parameters ? want.parameters['syscallMode'] : undefined;
    const rawExecMode: Object | undefined = want.parameters ? want.parameters['executionMode'] : undefined;
    const rawDiskGb: Object | undefined = want.parameters ? want.parameters['diskLimitGb'] : undefined;
    const rawMemMb: Object | undefined = want.parameters ? want.parameters['memLimitMb'] : undefined;
    const rawGms: Object | undefined = want.parameters ? want.parameters['enableGms'] : undefined;
    const rawForm: Object | undefined = want.parameters ? want.parameters['deviceForm'] : undefined;
    const rawInstId: Object | undefined = want.parameters ? want.parameters['instanceId'] : undefined;
    const rawShareApk: Object | undefined = want.parameters ? want.parameters['shareApk'] : undefined;
    const rawStopInst: Object | undefined = want.parameters ? want.parameters['stopInstance'] : undefined;
    const rawOpenNav: Object | undefined = want.parameters ? want.parameters['openNav'] : undefined;
    if (typeof rawOpenNav === 'string' && (rawOpenNav === 'wall' || rawOpenNav === 'apps' || rawOpenNav === 'devices')) {
      AppStorage.setOrCreate<string>('requestedNav', rawOpenNav);
      AppStorage.setOrCreate<number>('requestedNavSeq', (AppStorage.get<number>('requestedNavSeq') ?? 0) + 1);
    }
    const rawWallStart: Object | undefined = want.parameters ? want.parameters['wallStart'] : undefined;
    if (typeof rawWallStart === 'string' && rawWallStart.length > 0) {
      AppStorage.setOrCreate<string>('requestedWallStart', rawWallStart);
      AppStorage.setOrCreate<number>('requestedWallStartSeq', (AppStorage.get<number>('requestedWallStartSeq') ?? 0) + 1);
    }
    const rawDisplayHost: Object | undefined = want.parameters ? want.parameters['displayHost'] : undefined;
    if (typeof rawDisplayHost === 'string' && (rawDisplayHost === 'embedded' || rawDisplayHost === 'standalone')) {
      AppStorage.setOrCreate<string>('requestedDisplayHost', rawDisplayHost);
    }
    const autoStr: string = typeof rawAuto === 'string' ? rawAuto : '';
    const uiModeStr: string = typeof rawUiMode === 'string' ? rawUiMode : '';
    const gpuStr: string = typeof rawGpu === 'string' ? rawGpu : '';
    const resStr: string = typeof rawRes === 'string' ? rawRes : '';
    const hzStr: string = typeof rawHz === 'string' ? rawHz : (typeof rawHz === 'number' ? String(rawHz) : '');
    const setHzStr: string = typeof rawSetHz === 'string' ? rawSetHz : (typeof rawSetHz === 'number' ? String(rawSetHz) : '');
    const snapStr: string = typeof rawSnap === 'string' ? rawSnap : '';
    const cmdStr: string = typeof rawCmd === 'string' ? rawCmd : '';
    const cmdOutStr: string = typeof rawCmdOut === 'string' ? rawCmdOut : '';
    const dumpStr: string = typeof rawDump === 'string' ? rawDump : '';
    const tapStr: string = typeof rawTap === 'string' ? rawTap : '';
    const rootStr: string = typeof rawRoot === 'string' ? rawRoot : (typeof rawRoot === 'boolean' ? String(rawRoot) : '');
    const syscallStr: string = typeof rawSyscall === 'string' ? rawSyscall : '';
    const execModeStr: string = typeof rawExecMode === 'string' ? rawExecMode : '';
    const diskGbStr: string = typeof rawDiskGb === 'string' ? rawDiskGb : (typeof rawDiskGb === 'number' ? String(rawDiskGb) : '');
    const memMbStr: string = typeof rawMemMb === 'string' ? rawMemMb : (typeof rawMemMb === 'number' ? String(rawMemMb) : '');
    const gmsStr: string = typeof rawGms === 'string' ? rawGms : (typeof rawGms === 'boolean' ? String(rawGms) : '');
    const formStr: string = typeof rawForm === 'string' ? rawForm : '';
    const instIdStr: string = typeof rawInstId === 'string' ? rawInstId : '';
    if (formStr === 'pc' || formStr === 'tablet' || formStr === 'foldable' || formStr === 'phone' || formStr === 'mobile') {
      AppStorage.setOrCreate<string>('deviceFormOverride', formStr);
    }
    if (instIdStr.length > 0) {
      AppStorage.setOrCreate<string>('requestedInstanceId', instIdStr);
    }

    if (setHzStr.length > 0 && autoStr.length === 0) {
      const hz: number = Number(setHzStr);
      if (hz === 30 || hz === 45 || hz === 60 || hz === 90 || hz === 120) {
        AppStorage.setOrCreate<number>('refreshRate', hz);
        native.setRefreshRate(hz);
      }
      return;
    }

    const shareApkStr: string = typeof rawShareApk === 'string' ? rawShareApk : '';
    const stopInstStr: string = typeof rawStopInst === 'string' ? rawStopInst : '';
    if (shareApkStr.length > 0 && autoStr.length === 0) {
      native.addSharedAppAsync(this.context.filesDir, shareApkStr, '').catch(() => {});
      return;
    }
    if (stopInstStr.length > 0 && autoStr.length === 0) {
      native.daemonStopAsync(stopInstStr).catch(() => {});
      native.sendInstanceCtrlAsync(this.context.tempDir, stopInstStr, 'STOP', 15000).catch(() => {});
      return;
    }

    if (cmdStr.length > 0 && autoStr.length === 0) {
      if (native.getStatus(false).running && instIdStr.length === 0) {
        native.runGuestCmd(cmdStr, cmdOutStr);
      } else {
        const targetId: string = instIdStr.length > 0 ? instIdStr : 'inst_0';
        native.sendInstanceCtrlAsync(
          this.context.tempDir,
          targetId,
          `GUEST_CMD ${cmdOutStr}\t${cmdStr}`,
          30000
        ).catch(() => {});
      }
      return;
    }
    if (dumpStr.length > 0 && autoStr.length === 0) {
      native.dumpProcs(dumpStr);
      return;
    }
    if (tapStr.length > 0 && autoStr.length === 0) {
      const parts: string[] = tapStr.split(',');
      if (parts.length === 2) {
        const x: number = Number(parts[0]);
        const y: number = Number(parts[1]);
        if (!Number.isNaN(x) && !Number.isNaN(y)) {
          native.injectTap(x, y);
        }
      }
      return;
    }

    if (snapStr.length > 0 && autoStr.length === 0) {
      this.captureWindowSnapshot(snapStr);
      return;
    }

    if (uiModeStr === 'multiwindow' || uiModeStr === 'emulator') {
      AppStorage.setOrCreate<string>('requestedUiMode', uiModeStr);
    }
    if (gpuStr.length > 0) {
      AppStorage.setOrCreate<string>('gpuMode', gpuStr);
    }
    if (rootStr === 'true' || rootStr === 'false') {
      AppStorage.setOrCreate<string>('requestedEnableRoot', rootStr);
    }
    if (syscallStr === 'adaptive' || syscallStr === 'pure_seccomp' ||
        syscallStr === 'hybrid' || syscallStr === 'inline') {
      AppStorage.setOrCreate<string>('requestedSyscallMode', syscallStr);
    }
    if (execModeStr === 'native' || execModeStr === 'native_wcm' || execModeStr === 'wcm' ||
        execModeStr === 'hybrid_jit' || execModeStr === 'hybrid' ||
        execModeStr === 'no_accel' || execModeStr === 'noaccel' || execModeStr === 'interpreter' ||
        execModeStr === 'auto' || execModeStr === 'tier1_native' ||
        execModeStr === 'tier1s_signed_hsp' ||
        execModeStr === 'tier2_wasm_jit' || execModeStr === 'tier2_wasm_nocache' ||
        execModeStr === 'tier3_zero_jit') {
      const normExec: string = (execModeStr === 'native_wcm' || execModeStr === 'wcm')
        ? 'native_wcm'
        : ((execModeStr === 'no_accel' || execModeStr === 'noaccel' ||
            execModeStr === 'interpreter' || execModeStr === 'tier3_zero_jit')
          ? 'no_accel'
          : ((execModeStr === 'hybrid_jit' || execModeStr === 'hybrid' ||
              execModeStr === 'tier2_wasm_jit' || execModeStr === 'tier2_wasm_nocache') ? 'hybrid_jit' : 'native'));
      AppStorage.setOrCreate<string>('requestedExecutionMode', normExec);
      native.setExecutionMode(normExec);
    }
    if (diskGbStr.length > 0) {
      const gb: number = Number(diskGbStr);
      if (gb === 8 || gb === 16 || gb === 32 || gb === 64 || gb === 128) {
        AppStorage.setOrCreate<number>('requestedDiskLimitGb', gb);
      }
    }
    if (memMbStr.length > 0) {
      const mb: number = Number(memMbStr);
      if (mb >= 1024 && mb <= 32768) {
        AppStorage.setOrCreate<number>('requestedMemLimitMb', mb);
      }
    }
    if (gmsStr === 'true' || gmsStr === 'false') {
      AppStorage.setOrCreate<string>('requestedEnableGms', gmsStr);
    }
    if (resStr.length > 0) {
      AppStorage.setOrCreate<string>('resolution', resStr);
    }
    if (hzStr.length > 0) {
      const hz: number = Number(hzStr);
      if (hz === 30 || hz === 45 || hz === 60 || hz === 90 || hz === 120) {
        AppStorage.setOrCreate<number>('refreshRate', hz);
        AppStorage.setOrCreate<number>('requestedRefreshRate', hz);
      }
    }
    if (autoStr.length > 0 || !isNewWant) {
      AppStorage.setOrCreate<string>('autoStart', autoStr);
    }
    if (isNewWant && autoStr.length > 0) {
      this.launchSeq += 1;
      AppStorage.setOrCreate<number>('launchSeq', this.launchSeq);
    }
  }

  private captureWindowSnapshot(outPath: string): void {
    if (!this.mainWindow) {
      hilog.error(0x0000, TAG, 'captureWindowSnapshot: mainWindow unavailable');
      return;
    }
    this.mainWindow.snapshot().then((pm: image.PixelMap) => {
      pm.getImageInfo().then((info: image.ImageInfo) => {
        const w: number = info.size.width;
        const h: number = info.size.height;
        const buf: ArrayBuffer = new ArrayBuffer(w * h * 4);
        pm.readPixelsToBufferSync(buf);
        const ok: boolean = native.saveRawSnapshot(outPath, w, h, buf);
        hilog.info(0x0000, TAG, 'Snapshot saved %{public}s (%{public}dx%{public}d fmt=%{public}d ok=%{public}d)',
          outPath, w, h, info.pixelFormat, ok ? 1 : 0);
        pm.release();
      }).catch((err: Error) => {
        hilog.error(0x0000, TAG, 'snapshot getImageInfo failed: %{public}s', String(err));
        pm.release();
      });
    }).catch((err: Error) => {
      hilog.error(0x0000, TAG, 'window.snapshot failed: %{public}s', String(err));
    });
  }

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'EntryAbility onCreate');
    registerPrimaryBridgeContext(this.context);
    try {
      native.setSandboxFiles(this.context.filesDir);
    } catch (_e) {
    }
    AppStorage.setOrCreate<string>('sandboxTempDir', this.context.tempDir);
    AppStorage.setOrCreate<string>('sandboxFilesDir', this.context.filesDir);
    AppStorage.setOrCreate<number>('launchSeq', 0);
    AppStorage.setOrCreate<number>('safeTopVp', 0);
    AppStorage.setOrCreate<number>('safeBottomVp', 0);
    AppStorage.setOrCreate<number>('windowStatusType', window.WindowStatusType.UNDEFINED);
    AppStorage.setOrCreate<number>('foldStatus', display.FoldStatus.FOLD_STATUS_UNKNOWN);
    this.updateDisplayMetrics();
    try {
      if (display.isFoldable()) {
        display.on('foldStatusChange', (st: display.FoldStatus) => {
          AppStorage.setOrCreate<number>('foldStatus', st);
          this.updateDisplayMetrics();
        });
      }
    } catch (_e) {
    }
    const isDark: boolean = this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    AppStorage.setOrCreate<boolean>('isDarkMode', isDark);
    try {
      const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
      initAppLang(gs.language);
    } catch (_e) {
      initAppLang('auto');
    }
    try {
      const reaped: number = native.reapOrphans(this.context.filesDir);
      if (reaped > 0) {
        hilog.warn(0x0000, TAG, 'EntryAbility onCreate: reaped %{public}d orphan container processes', reaped);
      }
    } catch (_e) {
    }
    this.applyWant(want, false);
  }

  onConfigurationUpdate(newConfig: Configuration): void {
    const isDark: boolean = newConfig.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    AppStorage.setOrCreate<boolean>('isDarkMode', isDark);
    updateDecorButtonTheme(this.mainWindow, isDark);
    try {
      const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
      initAppLang(gs.language);
    } catch (_e) {
    }
  }

  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'EntryAbility onNewWant');
    this.applyWant(want, true);
  }

  onForeground(): void {
    registerActiveBridgeContext(this.context);
    AppStorage.setOrCreate<boolean>('entryForeground', true);
  }

  onBackground(): void {
    AppStorage.setOrCreate<boolean>('entryForeground', false);
  }

  onDestroy(): void {
    hilog.warn(0x0000, TAG, 'EntryAbility onDestroy -> removing tray & fast-killing all container daemons cleanly');
    StatusBarTray.instance().remove();
    try {
      native.daemonFastKillAll();
      native.fastKillContainer();
    } catch (_e) {
    }
    try {
      this.context.getApplicationContext().killAllProcesses(true).catch(() => {});
    } catch (_e) {
    }
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    try {
      this.mainWindow = windowStage.getMainWindowSync();
      AppStorage.setOrCreate<window.Window>('mainWindowRef', this.mainWindow);
      this.mainWindow.on('windowEvent', (ev: window.WindowEventType) => {
        if (ev === window.WindowEventType.WINDOW_ACTIVE) {
          AppStorage.setOrCreate<boolean>('entryForeground', true);
        } else if (ev === window.WindowEventType.WINDOW_INACTIVE) {
          AppStorage.setOrCreate<boolean>('entryForeground', false);
        }
      });
    } catch (e) {
      hilog.error(0x0000, TAG, 'getMainWindowSync failed: %{public}s', String(e));
    }
    try {
      windowStage.on('windowStageClose', (): boolean => {
        const quitting: boolean = AppStorage.get<boolean>('trayQuitting') === true;
        if (quitting || !StatusBarTray.instance().isRegistered()) {
          return false;
        }
        try {
          const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
          if (gs.minimizeToTrayOnClose === false) {
            return false;
          }
        } catch (_e) {
        }
        this.context.hideAbility().catch(() => {});
        return true;
      });
    } catch (e) {
      hilog.warn(0x0000, TAG, 'windowStageClose hook skipped: %{public}s', String(e));
    }
    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(0x0000, TAG, 'Failed to load Index: %{public}s', JSON.stringify(err));
        return;
      }
      requestPublicDirPermissions(this.context).catch(() => {});
      if (isPcDevice()) {
        requestClipboardPermission(this.context).catch(() => {});
        StatusBarTray.instance().ensureRegistered(this.context).catch(() => {});
      }
      try {
        const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
        if (gs.customMounts && gs.customMounts.length > 0) {
          activatePersistedFolders(gs.customMounts).catch(() => {});
        }
      } catch (_e) {
      }
      if (this.mainWindow) {
        if (!isPcDevice()) {
          this.mainWindow.setWindowLayoutFullScreen(true).catch(() => {});
        }
        const isDark: boolean = this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
        const rightAvoid: number = applyImmersiveDecor(this.mainWindow, 48, isDark);
        AppStorage.setOrCreate<number>('mainDecorRightAvoidVp', rightAvoid);
        this.updateAvoidArea(this.mainWindow);
        this.updateWindowMetrics(this.mainWindow);
        try {
          const ws: window.WindowStatusType = this.mainWindow.getWindowStatus();
          AppStorage.setOrCreate<number>('windowStatusType', ws);
        } catch (_e) {
        }
        try {
          this.mainWindow.on('avoidAreaChange', () => {
            if (this.mainWindow) {
              this.updateAvoidArea(this.mainWindow);
            }
          });
        } catch (_e) {
        }
        try {
          this.mainWindow.on('windowStatusChange', (ws: window.WindowStatusType) => {
            AppStorage.setOrCreate<number>('windowStatusType', ws);
            if (this.mainWindow) {
              this.updateAvoidArea(this.mainWindow);
              this.updateWindowMetrics(this.mainWindow);
            }
          });
        } catch (_e) {
        }
        try {
          this.mainWindow.on('windowSizeChange', () => {
            if (this.mainWindow) {
              this.updateWindowMetrics(this.mainWindow);
              this.updateAvoidArea(this.mainWindow);
            }
          });
        } catch (_e) {
        }
      }
    });
  }
}
