import { AbilityConstant, UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { KeyboardAvoidMode, window } from '@kit.ArkUI';
import native from 'libentry.so';
import { AndroidAppItem, AppWindowPref, appWindowPrefs, loadCachedAppList } from '../common/AppWindowPrefs';
import { daemonClient } from '../common/DaemonClient';
import { getDeviceFormFactor, getHostCapability, isPcDevice, isPhoneStandaloneOnlyMode } from '../common/DeviceProfile';
import { getAppBundleName } from '../common/UserDirHelper';
import { hostImeManager } from '../common/HostImeController';
import { registerActiveBridgeContext } from '../common/ShareAndSafBridge';
import { initAppLang } from '../common/I18n';
import { DeviceInstance, GlobalSettings, instanceManager } from '../model/InstanceModel';
import {
  applyImmersiveDecor,
  applyMissionIconAndQuickBar,
  cleanupQuickBarGroup,
  mapAndroidOrientationToOhos,
  registerAbilityWindow,
  registerSlotWindow,
  unregisterAbilityWindow,
  unregisterSlotWindow
} from '../common/WindowHelper';

const TAG: string = 'SvboxAppWin';
let nextAppWinSeq: number = 1;

export default class AppWindowAbility extends UIAbility {
  private localStorage: LocalStorage = new LocalStorage();
  private instanceId: string = 'inst_0';
  private displaySlot: number = -1;
  private androidPkg: string = '';
  private mainWindow: window.Window | undefined = undefined;
  private quickBarGroupKey: string = '';
  private winToken: string = `appwin_${nextAppWinSeq++}`;

  private resolveTargetInstanceId(rawInst: Object | undefined): string {
    if (typeof rawInst === 'string' && rawInst.length > 0) {
      return rawInst;
    }
    try {
      const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
      if (gs.fusionDeviceId && gs.fusionDeviceId.length > 0) {
        return gs.fusionDeviceId;
      }
    } catch (_e) {
    }
    return 'inst_0';
  }

  private updateAvoidArea(win: window.Window): void {
    try {
      const uiCtx = win.getUIContext();
      const sysArea: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const navArea: window.AvoidArea = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      let topVp: number = uiCtx.px2vp(sysArea.topRect.height);
      const bottomVp: number = uiCtx.px2vp(Math.max(sysArea.bottomRect.height, navArea.bottomRect.height));
      let ws: number = window.WindowStatusType.UNDEFINED;
      try {
        ws = win.getWindowStatus();
        this.localStorage.setOrCreate<number>('winStatusType', ws);
      } catch (_ws) {
      }
      // On Tablet Floating Window, system 3-dot bar sits at top ~36vp even when TYPE_SYSTEM is 0
      if (!isPcDevice() && ws === window.WindowStatusType.FLOATING && topVp < 32) {
        topVp = 36;
      }
      this.localStorage.setOrCreate<number>('safeTopVp', topVp > 0 ? Math.ceil(topVp) : 0);
      this.localStorage.setOrCreate<number>('safeBottomVp', bottomVp > 0 ? Math.ceil(bottomVp) : 0);
    } catch (_e) {
    }
  }

  private getCurrentSlot(): number {
    const stored: number | undefined = this.localStorage.get<number>('displaySlot');
    if (stored !== undefined && stored >= 1) {
      this.displaySlot = stored;
    }
    return this.displaySlot;
  }

  private parseWant(want: Want, isRelaunch: boolean): void {
    const params = want.parameters;
    this.instanceId = this.resolveTargetInstanceId(params ? params['instanceId'] : undefined);
    const pkg: string = params && typeof params['androidPkg'] === 'string'
      ? (params['androidPkg'] as string) : '';
    const comp: string = params && typeof params['androidComp'] === 'string'
      ? (params['androidComp'] as string) : '';
    const label: string = params && typeof params['androidLabel'] === 'string'
      ? (params['androidLabel'] as string) : pkg;
    const moveTaskRaw: string = params && typeof params['moveTaskId'] === 'string'
      ? (params['moveTaskId'] as string) : '';
    const moveTaskId: number = moveTaskRaw.length > 0 ? parseInt(moveTaskRaw, 10) : -1;

    if (pkg.length > 0) {
      this.androidPkg = pkg;
    }
    if (this.displaySlot < 1 && this.androidPkg.length > 0 && daemonClient.isRunning(this.instanceId)) {
      this.displaySlot = native.daemonAllocDisplaySlot(this.instanceId, this.androidPkg);
    }

    this.localStorage.setOrCreate<string>('instanceId', this.instanceId);
    this.localStorage.setOrCreate<string>('winToken', this.winToken);
    this.localStorage.setOrCreate<string>('androidPkg', this.androidPkg);
    this.localStorage.setOrCreate<string>('androidComp', comp);
    this.localStorage.setOrCreate<string>('androidLabel', label.length > 0 ? label : this.androidPkg);
    this.localStorage.setOrCreate<number>('displaySlot', this.displaySlot);
    this.localStorage.setOrCreate<number>('moveTaskId', isNaN(moveTaskId) ? -1 : moveTaskId);
    this.localStorage.setOrCreate<string>('sandboxTempDir', this.context.tempDir);
    this.localStorage.setOrCreate<string>('sandboxFilesDir', this.context.filesDir);
    this.localStorage.setOrCreate<number>('safeTopVp', 0);
    this.localStorage.setOrCreate<number>('safeBottomVp', 0);

    if (isRelaunch) {
      const seq: number = (this.localStorage.get<number>('relaunchSeq') ?? 0) + 1;
      this.localStorage.setOrCreate<number>('relaunchSeq', seq);
    }
  }

  private syncLangFromDisk(): void {
    try {
      instanceManager.reloadFromDisk(this.context.filesDir);
      const gs: GlobalSettings = instanceManager.getGlobalSettings(this.context.filesDir);
      initAppLang(gs.language);
    } catch (_e) {
    }
  }

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'AppWindowAbility onCreate');
    this.syncLangFromDisk();
    this.parseWant(want, false);
    const cap = getHostCapability(this.context.filesDir);
    if (isPhoneStandaloneOnlyMode(cap)) {
      hilog.info(0x0000, TAG, 'Phone Mode restricts freeform AppWindowAbility -> redirecting to EmulatorWindowAbility');
      const inst: DeviceInstance | undefined = instanceManager.getById(this.context.filesDir, this.instanceId);
      const emuWant: Want = {
        bundleName: getAppBundleName(),
        abilityName: 'EmulatorWindowAbility',
        parameters: {
          'instanceId': this.instanceId,
          'instanceName': inst ? inst.name : 'Android 14',
          'resolutionKey': inst ? inst.resolutionKey : '720x1280',
        },
      };
      this.context.startAbility(emuWant).catch(() => {});
      if (this.androidPkg.length > 0 && daemonClient.isRunning(this.instanceId)) {
        const compArg: string = String(want.parameters?.['androidComp'] ?? '').trim();
        const cmd: string = compArg.length > 0
          ? `LAUNCH_APP 0 ${this.androidPkg} ${compArg}`
          : `LAUNCH_APP 0 ${this.androidPkg}`;
        native.daemonWmRpcAsync(this.instanceId, cmd).catch(() => {});
      }
      this.context.terminateSelf().catch(() => {});
      return;
    }
  }

  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, TAG, 'AppWindowAbility onNewWant pkg=%{public}s', this.androidPkg);
    this.syncLangFromDisk();
    this.parseWant(want, true);
  }

  onForeground(): void {
    registerActiveBridgeContext(this.context);
    this.syncLangFromDisk();
    try {
      const inst: DeviceInstance | undefined = instanceManager.getFreshById(this.context.filesDir, this.instanceId);
      if (this.mainWindow && inst) {
        this.mainWindow.setWindowKeepScreenOn(inst.preventSleep === true).catch(() => {});
      }
    } catch (_e) {
    }
    const slot: number = this.getCurrentSlot();
    if (slot >= 1 && daemonClient.isRunning(this.instanceId)) {
      try {
        native.daemonSetDisplayVisible(this.instanceId, slot, true);
        native.daemonNotifyWindowActive(this.instanceId, slot, true);
        hostImeManager.setWindowActive(slot, true, this.instanceId);
        native.daemonWmRpcAsync(this.instanceId, `FOCUS_DISPLAY ${slot}`).catch(() => {});
      } catch (_e) {
      }
    }
  }

  onBackground(): void {
    const slot: number = this.getCurrentSlot();
    if (slot >= 1 && daemonClient.isRunning(this.instanceId)) {
      try {
        hostImeManager.setWindowActive(slot, false, this.instanceId);
        native.daemonNotifyWindowActive(this.instanceId, slot, false);
        native.daemonSetDisplayVisible(this.instanceId, slot, false);
      } catch (_e) {
      }
    }
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    registerActiveBridgeContext(this.context);
    try {
      const win: window.Window = windowStage.getMainWindowSync();
      this.mainWindow = win;
      registerAbilityWindow(this.winToken, win);
      if (!isPcDevice()) {
        win.setWindowLayoutFullScreen(true).catch(() => {});
      }
      const curSlot: number = this.getCurrentSlot();
      if (curSlot >= 1) {
        registerSlotWindow(curSlot, win);
        hostImeManager.registerWindow(curSlot, win, 0, this.instanceId);
      }

      const globalHz: number = AppStorage.get<number>('refreshRate') ?? 120;
      let appMeta: AndroidAppItem | undefined = undefined;
      let cachedApps: AndroidAppItem[] = AppStorage.get<AndroidAppItem[]>('androidApps') ?? [];
      if (cachedApps.length === 0) {
        const targetInst: DeviceInstance | undefined =
          instanceManager.getById(this.context.filesDir, this.instanceId) ??
          instanceManager.getById(this.context.filesDir, 'inst_0') ??
          instanceManager.getAll(this.context.filesDir)[0];
        cachedApps = loadCachedAppList(this.context.filesDir, targetInst ? targetInst.dataSubdir : 'userdata14');
      }
      for (let i: number = 0; i < cachedApps.length; i++) {
        if (cachedApps[i].packageName === this.androidPkg) {
          appMeta = cachedApps[i];
          break;
        }
      }
      const pref: AppWindowPref = appWindowPrefs.getPref(this.context.filesDir, this.androidPkg, appMeta, globalHz);
      if (curSlot >= 1) {
        try {
          native.daemonSetRefreshRate(this.instanceId, curSlot, pref.refreshRate);
        } catch (_e) {
        }
      }

      if (isPcDevice()) {
        if (pref.mode === 'fixed_portrait' || pref.mode === 'fixed_landscape') {
          const ratio: number = pref.mode === 'fixed_landscape' ? (1280.0 / 720.0) : (720.0 / 1280.0);
          const initW: number = pref.mode === 'fixed_landscape'
            ? (pref.winW >= 640 ? pref.winW : 1280)
            : (pref.winW >= 360 ? pref.winW : 720);
          const initH: number = Math.round(initW / ratio);
          try {
            win.resize(initW, initH);
          } catch (_e) {
          }
          try {
            win.setContentAspectRatio(ratio, false, false).catch(() => {});
          } catch (_e) {
          }
        } else {
          try {
            win.resize(pref.winW, pref.winH);
          } catch (_e) {
          }
          try {
            win.resetAspectRatio().catch(() => {});
          } catch (_e) {
          }
        }
      } else {
        // Mobile / Tablet: never lock aspect ratio so system Split-Screen & Floating Window stay enabled,
        // and immediately align HarmonyOS window orientation to the Android app's manifest orientation
        // (e.g. portrait-only apps like Bilibili stay portrait with zero black bars).
        try {
          win.resetAspectRatio().catch(() => {});
        } catch (_e) {
        }
        try {
          const initOri: number = appMeta ? appMeta.orientation : -1;
          win.setPreferredOrientation(mapAndroidOrientationToOhos(initOri)).catch(() => {});
        } catch (_e) {
        }
      }

      const props: window.WindowProperties = win.getWindowProperties();
      this.localStorage.setOrCreate<number>('winPxW', props.windowRect.width);
      this.localStorage.setOrCreate<number>('winPxH', props.windowRect.height);
      this.localStorage.setOrCreate<number>('decorRightAvoidVp', 136);

      win.on('windowSizeChange', (sz: window.Size) => {
        this.localStorage.setOrCreate<number>('winPxW', sz.width);
        this.localStorage.setOrCreate<number>('winPxH', sz.height);
      });

      win.on('windowEvent', (ev: window.WindowEventType) => {
        const slot: number = this.getCurrentSlot();
        if (slot < 1 || !daemonClient.isRunning(this.instanceId)) return;
        if (ev === window.WindowEventType.WINDOW_ACTIVE) {
          try {
            native.daemonNotifyWindowActive(this.instanceId, slot, true);
            hostImeManager.setWindowActive(slot, true, this.instanceId);
            native.daemonWmRpcAsync(this.instanceId, `FOCUS_DISPLAY ${slot}`).catch(() => {});
          } catch (_e) {
          }
        } else if (ev === window.WindowEventType.WINDOW_INACTIVE) {
          try {
            native.daemonNotifyWindowActive(this.instanceId, slot, false);
          } catch (_e) {
          }
          hostImeManager.setWindowActive(slot, false, this.instanceId);
        }
      });
    } catch (err) {
      hilog.error(0x0000, TAG, 'windowStage setup error: %{public}s', String(err));
    }

    windowStage.loadContent('pages/AppWindowPage', this.localStorage, (err) => {
      if (err.code) {
        hilog.error(0x0000, TAG, 'Failed to load AppWindowPage: %{public}s', JSON.stringify(err));
        return;
      }
      if (!this.mainWindow) return;
      try {
        this.mainWindow.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
      } catch (_e) {
      }
      this.updateAvoidArea(this.mainWindow);
      try {
        this.mainWindow.on('avoidAreaChange', () => {
          if (this.mainWindow) this.updateAvoidArea(this.mainWindow);
        });
      } catch (_e) {
      }
      try {
        this.mainWindow.on('windowStatusChange', (st: window.WindowStatusType) => {
          this.localStorage.setOrCreate<number>('winStatusType', st);
          if (this.mainWindow) {
            this.updateAvoidArea(this.mainWindow);
            try {
              const p: window.WindowProperties = this.mainWindow.getWindowProperties();
              if (p.windowRect.width > 0 && p.windowRect.height > 0) {
                this.localStorage.setOrCreate<number>('winPxW', p.windowRect.width);
                this.localStorage.setOrCreate<number>('winPxH', p.windowRect.height);
              }
            } catch (_pe) {
            }
          }
        });
      } catch (_e) {
      }
      const rightAvoid: number = isPcDevice()
        ? applyImmersiveDecor(this.mainWindow, 38, false)
        : 0;
      if (!isPcDevice()) {
        try {
          this.mainWindow.setWindowSystemBarProperties({
            statusBarColor: '#00000000',
            navigationBarColor: '#00000000',
            statusBarContentColor: '#000000',
            navigationBarContentColor: '#000000',
          }).catch(() => {});
        } catch (_e) {
        }
      }
      this.localStorage.setOrCreate<number>('decorRightAvoidVp', rightAvoid);

      const title: string = this.localStorage.get<string>('androidLabel') ?? this.androidPkg;
      const iconsDir: string = native.daemonGetIconsDir(this.instanceId);
      const iconPath: string = iconsDir.length > 0 ? `${iconsDir}/${this.androidPkg}.png` : '';
      this.localStorage.setOrCreate<boolean>('iconSetupStarted', iconPath.length > 0);
      applyMissionIconAndQuickBar(this.context, this.mainWindow, this.androidPkg, title, iconPath)
        .then((grp: string) => {
          if (grp.length > 0) {
            this.quickBarGroupKey = grp;
            this.localStorage.setOrCreate<string>('quickBarGroupKey', grp);
          }
        });
    });
  }

  onDestroy(): void {
    const slot: number = this.getCurrentSlot();
    hilog.info(0x0000, TAG, 'AppWindowAbility onDestroy inst=%{public}s slot=%{public}d pkg=%{public}s (keeping Fusion daemon alive)',
      this.instanceId, slot, this.androidPkg);
    const grp: string = this.quickBarGroupKey.length > 0
      ? this.quickBarGroupKey
      : (this.localStorage.get<string>('quickBarGroupKey') ?? '');
    if (grp.length > 0) {
      cleanupQuickBarGroup(this.context, grp);
    }
    const pulledBack: boolean = this.localStorage.get<boolean>('pulledBack') ?? false;
    unregisterAbilityWindow(this.winToken);
    if (slot >= 1) {
      const pkg: string = this.androidPkg;
      hostImeManager.unregisterWindow(slot, this.instanceId);
      unregisterSlotWindow(slot);
      try {
        if (daemonClient.isRunning(this.instanceId)) {
          const instId: string = this.instanceId;
          const finishDestroy = (): void => {
            native.daemonWmRpcAsync(instId, `DESTROY_DISPLAY ${slot}`, 4000)
              .catch(() => '')
              .then(() => {
                try {
                  native.daemonReleaseDisplaySlot(instId, slot);
                } catch (_re) {
                }
              });
          };
          if (!pulledBack) {
            native.daemonWmRpcAsync(instId, `CLOSE_APP ${slot} ${pkg}`, 2500)
              .catch(() => '')
              .then(() => {
                finishDestroy();
              });
          } else {
            finishDestroy();
          }
        }
      } catch (_e) {
      }
      this.displaySlot = -1;
    }
  }
}
