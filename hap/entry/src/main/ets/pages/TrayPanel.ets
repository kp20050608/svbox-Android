import { common, contextConstant, StartOptions, Want } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { FontSize, Radius, Spacing } from '../common/DesignTokens';
import { tr } from '../common/I18n';
import { getAppBundleName } from '../common/UserDirHelper';
import { TRAY_STALE_MS, TrayBridge, TrayDeviceItem, TrayQuickAppItem, TraySnapshot } from '../common/TrayBridge';

@Entry({ useSharedStorage: true })
@Component
struct TrayPanel {
  @LocalStorageProp('trayFilesDir') trayFilesDir: string = '';
  @State private snap: TraySnapshot = new TraySnapshot();
  @State private isStale: boolean = false;
  @State private showApps: boolean = false;
  private pollTimer: number = -1;
  private lastReportedH: number = 0;
  private hostFilesDir: string = '';

  aboutToAppear(): void {
    try {
      const ctx: common.UIExtensionContext = this.getUIContext().getHostContext() as common.UIExtensionContext;
      if (ctx && ctx.filesDir && ctx.filesDir.length > 0) {
        this.hostFilesDir = ctx.filesDir;
      }
    } catch (_e) {
    }
    this.refreshState();
    this.pollTimer = setInterval((): void => {
      this.refreshState();
    }, 600);
  }

  aboutToDisappear(): void {
    if (this.pollTimer >= 0) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  private resolveDir(): string {
    if (this.hostFilesDir.length > 0) return this.hostFilesDir;
    if (this.trayFilesDir.length > 0) return this.trayFilesDir;
    return '/data/storage/el2/base/haps/entry/files';
  }

  private refreshState(): void {
    const dir: string = this.resolveDir();
    const s: TraySnapshot | undefined = TrayBridge.readState(dir);
    if (s) {
      this.snap = s;
      this.isStale = (Date.now() - s.updatedAt) > TRAY_STALE_MS;
    } else {
      this.isStale = true;
    }
    this.syncPanelHeight();
  }

  private syncPanelHeight(): void {
    const devRows: number = Math.max(1, Math.min(4, this.snap.devices.length));
    const hasAppsToggle: boolean = this.snap.quickApps.length > 0;
    const appsExtra: number = hasAppsToggle
      ? (this.showApps ? 34 + Math.ceil(this.snap.quickApps.length / 2) * 34 : 34)
      : 0;
    const calcH: number = Math.max(176, Math.min(440, 62 + devRows * 46 + appsExtra + 46));
    if (calcH !== this.lastReportedH) {
      this.lastReportedH = calcH;
      TrayBridge.writePanelHeight(this.resolveDir(), calcH);
    }
  }

  private sendCmd(cmd: string, targetId: string = '', extra: string = ''): void {
    TrayBridge.sendCommand(this.resolveDir(), cmd, targetId, extra);
    if (this.isStale && (cmd === 'open_main' || cmd === 'open_settings')) {
      try {
        const ctx: common.UIExtensionContext = this.getUIContext().getHostContext() as common.UIExtensionContext;
        const want: Want = {
          bundleName: getAppBundleName(),
          moduleName: 'entry',
          abilityName: 'EntryAbility',
          parameters: { 'fromTray': true },
        };
        const options: StartOptions = {
          processMode: contextConstant.ProcessMode.ATTACH_TO_STATUS_BAR_ITEM,
          startupVisibility: contextConstant.StartupVisibility.STARTUP_SHOW,
        };
        ctx.startAbility(want, options).catch((_e: BusinessError): void => {});
      } catch (_e) {
      }
    }
  }

  build() {
    Column({ space: 8 }) {
      // Header
      Row({ space: 8 }) {
        Stack({ alignContent: Alignment.BottomEnd }) {
          Image($r('app.media.startIcon'))
            .width(26)
            .height(26)
            .objectFit(ImageFit.Contain)
            .draggable(false)
          Circle({ width: 8, height: 8 })
            .fill(this.snap.runningCount > 0 ? $r('sys.color.confirm') : $r('sys.color.icon_tertiary'))
            .stroke($r('sys.color.background_primary'))
            .strokeWidth(1.5)
        }
        .width(26)
        .height(26)
        Column({ space: 2 }) {
          Text(tr('SVBox 模拟器', 'SVBox Emulator', this.snap.lang))
            .fontSize(FontSize.BODY_LG)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_primary'))
          Text(
            this.isStale
              ? tr('主程序未响应', 'Main app not running', this.snap.lang)
              : (this.snap.runningCount > 0
                ? tr(`${this.snap.runningCount} 台运行 · CPU ${this.snap.totalCpuPct}% · ${this.snap.totalMemMb} MB`,
                     `${this.snap.runningCount} running · CPU ${this.snap.totalCpuPct}% · ${this.snap.totalMemMb} MB`,
                     this.snap.lang)
                : tr('当前无运行设备', 'No running devices', this.snap.lang))
          )
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_secondary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)

        Button(tr('打开', 'Open', this.snap.lang), { type: ButtonType.Capsule })
          .height(26)
          .padding({ left: 10, right: 10 })
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_on_primary'))
          .backgroundColor($r('sys.color.brand'))
          .onClick(() => {
            this.sendCmd('open_main');
          })
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Divider().color($r('sys.color.comp_divider')).opacity(0.4)

      // Device list
      if (this.snap.devices.length === 0) {
        Text(tr('尚未配置设备', 'No devices configured', this.snap.lang))
          .fontSize(FontSize.CAPTION)
          .fontColor($r('sys.color.font_tertiary'))
          .width('100%')
          .textAlign(TextAlign.Center)
          .padding({ top: 12, bottom: 12 })
      } else {
        Column({ space: 6 }) {
          ForEach(
            this.snap.devices.slice(0, 4),
            (dev: TrayDeviceItem) => {
              Row({ space: 8 }) {
                Circle({ width: 7, height: 7 })
                  .fill(
                    dev.running
                      ? (dev.paused ? $r('sys.color.warning') : $r('sys.color.confirm'))
                      : $r('sys.color.icon_tertiary')
                  )
                Column({ space: 1 }) {
                  Text(dev.name)
                    .fontSize(FontSize.CAPTION)
                    .fontWeight(FontWeight.Medium)
                    .fontColor($r('sys.color.font_primary'))
                    .maxLines(1)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                  Text(
                    dev.running
                      ? (dev.paused
                        ? tr('已暂停', 'Paused', this.snap.lang)
                        : (dev.wmReady
                          ? tr(`运行中 · ${dev.fps} FPS`, `Running · ${dev.fps} FPS`, this.snap.lang)
                          : tr('启动中...', 'Starting...', this.snap.lang)))
                      : tr('已停止', 'Stopped', this.snap.lang)
                  )
                    .fontSize(10)
                    .fontColor($r('sys.color.font_tertiary'))
                    .maxLines(1)
                }
                .layoutWeight(1)
                .alignItems(HorizontalAlign.Start)

                if (dev.running) {
                  Button(tr('窗口', 'Show', this.snap.lang), { type: ButtonType.Capsule })
                    .height(24)
                    .padding({ left: 8, right: 8 })
                    .fontSize(11)
                    .fontColor($r('sys.color.font_emphasize'))
                    .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                    .onClick(() => {
                      this.sendCmd('open_device', dev.id);
                    })
                  Button(
                    dev.paused ? tr('恢复', 'Resume', this.snap.lang) : tr('暂停', 'Pause', this.snap.lang),
                    { type: ButtonType.Capsule }
                  )
                    .height(24)
                    .padding({ left: 8, right: 8 })
                    .fontSize(11)
                    .fontColor($r('sys.color.font_primary'))
                    .backgroundColor($r('sys.color.comp_background_tertiary'))
                    .onClick(() => {
                      this.sendCmd('toggle_pause', dev.id, dev.paused ? '0' : '1');
                    })
                  Button(tr('停止', 'Stop', this.snap.lang), { type: ButtonType.Capsule })
                    .height(24)
                    .padding({ left: 8, right: 8 })
                    .fontSize(11)
                    .fontColor($r('sys.color.warning'))
                    .backgroundColor($r('sys.color.comp_background_tertiary'))
                    .onClick(() => {
                      this.sendCmd('stop_device', dev.id);
                    })
                } else {
                  Button(tr('启动', 'Start', this.snap.lang), { type: ButtonType.Capsule })
                    .height(24)
                    .padding({ left: 10, right: 10 })
                    .fontSize(11)
                    .fontColor($r('sys.color.font_emphasize'))
                    .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
                    .onClick(() => {
                      this.sendCmd('start_device', dev.id);
                    })
                }
              }
              .width('100%')
              .height(40)
              .padding({ left: 8, right: 8 })
              .borderRadius(Radius.MD)
              .backgroundColor($r('sys.color.comp_background_secondary'))
              .alignItems(VerticalAlign.Center)
            },
            (dev: TrayDeviceItem): string => `${dev.id}_${dev.running}_${dev.paused}_${dev.wmReady}_${this.snap.lang}`
          )
        }
        .width('100%')
      }

      // Quick Fusion Apps (expandable)
      if (this.snap.quickApps.length > 0) {
        Column({ space: 6 }) {
          Row() {
            Text(tr(`快捷融合应用 (${this.snap.quickApps.length})`, `Quick Fusion Apps (${this.snap.quickApps.length})`, this.snap.lang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))
              .layoutWeight(1)
            Text(this.showApps ? tr('收起', 'Hide', this.snap.lang) : tr('展开', 'Show', this.snap.lang))
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
          }
          .width('100%')
          .height(24)
          .padding({ left: 4, right: 4 })
          .onClick(() => {
            this.showApps = !this.showApps;
            this.syncPanelHeight();
          })

          if (this.showApps) {
            Grid() {
              ForEach(
                this.snap.quickApps,
                (app: TrayQuickAppItem) => {
                  GridItem() {
                    Button(app.label, { type: ButtonType.Normal })
                      .width('100%')
                      .height(28)
                      .borderRadius(Radius.SM)
                      .fontSize(11)
                      .fontColor($r('sys.color.font_primary'))
                      .backgroundColor($r('sys.color.comp_background_secondary'))
                      .onClick(() => {
                        this.sendCmd('open_app', app.pkg, app.label);
                      })
                  }
                },
                (app: TrayQuickAppItem): string => app.pkg
              )
            }
            .columnsTemplate('1fr 1fr')
            .columnsGap(6)
            .rowsGap(6)
            .width('100%')
          }
        }
        .width('100%')
      }

      Divider().color($r('sys.color.comp_divider')).opacity(0.4)

      // Footer
      Row({ space: 8 }) {
        if (this.snap.runningCount > 0) {
          Button(tr('全部停止', 'Stop All', this.snap.lang), { type: ButtonType.Capsule })
            .height(26)
            .padding({ left: 10, right: 10 })
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.warning'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .onClick(() => {
              this.sendCmd('stop_all');
            })
        }
        Button(tr('设置', 'Settings', this.snap.lang), { type: ButtonType.Capsule })
          .height(26)
          .padding({ left: 10, right: 10 })
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_primary'))
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .onClick(() => {
            this.sendCmd('open_settings');
          })
        Blank()
        Button(tr('彻底退出', 'Quit', this.snap.lang), { type: ButtonType.Capsule })
          .height(26)
          .padding({ left: 10, right: 10 })
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.warning'))
          .backgroundColor($r('sys.color.comp_background_tertiary'))
          .onClick(() => {
            this.sendCmd('quit');
          })
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)
    }
    .width('100%')
    .height('100%')
    .padding(Spacing.MD)
  }
}
