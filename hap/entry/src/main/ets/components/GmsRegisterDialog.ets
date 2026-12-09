import { common, Want } from '@kit.AbilityKit';
import { LengthUnit } from '@kit.ArkUI';
import { pasteboard } from '@kit.BasicServicesKit';
import { webview } from '@kit.ArkWeb';
import native from 'libentry.so';
import {
  ControlSize,
  FontSize,
  IconSize,
  Radius,
  Spacing
} from '../common/DesignTokens';
import { getAppLang, tr } from '../common/I18n';
import { imageManager } from '../common/ImageManager';
import { DeviceInstance } from '../model/InstanceModel';

const GMS_UNCERTIFIED_URL: string = 'https://www.google.com/android/uncertified/';
const CHROME_DESKTOP_UA: string =
  'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36';

@Component
export struct GmsRegisterSheet {
  instance: DeviceInstance | undefined = undefined;
  filesDir: string = '';
  isInstanceRunning: boolean = false;
  @Prop compactLayout: boolean = false;
  onClose: () => void = (): void => {};
  onRefreshAndRestart: () => Promise<void> = async (): Promise<void> => {};
  onToast: (msg: string) => void = (): void => {};

  private webCtrl: webview.WebviewController = new webview.WebviewController();
  private pollTimer: number = -1;

  @StorageProp('appLang') appLang: string = getAppLang();
  @State private gsfAndroidId: string = '';
  @State private gmsInstalled: boolean = true;
  @State private currentUrl: string = GMS_UNCERTIFIED_URL;
  @State private pageLoading: boolean = true;
  @State private prefilledOnce: boolean = false;
  @State private refreshing: boolean = false;
  @State private checkingIn: boolean = false;

  aboutToAppear(): void {
    this.probeGmsInstalled();
    this.loadGsfId();
    if (this.gsfAndroidId.length === 0) {
      this.pollTimer = setInterval(() => {
        this.loadGsfId();
        if (this.gsfAndroidId.length > 0) {
          this.stopPoll();
          this.prefillGsfIdInWeb(false);
        }
      }, 2000);
    }
  }

  private async probeGmsInstalled(): Promise<void> {
    if (this.filesDir.length === 0) return;
    try {
      const st = await imageManager.probeItemStatus('gms_full', this.filesDir, '');
      this.gmsInstalled = st.installed;
    } catch (_e) {
    }
  }

  private async triggerCheckinAndRefresh(): Promise<void> {
    if (this.checkingIn) return;
    this.checkingIn = true;
    try {
      this.loadGsfId();
      if (this.gsfAndroidId.length > 0) {
        this.prefillGsfIdInWeb(false);
        this.onToast(tr(`已检测到 GSF ID：${this.gsfAndroidId}`, `Detected GSF ID: ${this.gsfAndroidId}`, this.appLang));
        return;
      }
      if (this.isInstanceRunning && this.instance && this.instance.id.length > 0) {
        const tempDir: string = AppStorage.get<string>('sandboxTempDir') ?? '/data/storage/el2/base/haps/entry/temp';
        await native.daemonRunGuestCmdAsync(
          this.instance.id,
          'am broadcast -a android.server.checkin.CHECKIN >/dev/null 2>&1 || true; am startservice -n com.google.android.gsf/.checkin.CheckinService >/dev/null 2>&1 || true',
          `${tempDir}/gsf_checkin_${Date.now()}.txt`
        );
        this.onToast(tr('已触发 Google 服务签入，请稍候 5~10 秒自动刷新 ID', 'Triggered Google checkin; ID will refresh in ~5-10s', this.appLang));
      } else {
        this.onToast(tr('请先启用完整 GMS 并启动设备联网，约 10 秒后即可生成 GSF ID', 'Enable Full GMS and start the device online to generate a GSF ID', this.appLang));
      }
    } catch (_e) {
    } finally {
      this.checkingIn = false;
    }
  }

  aboutToDisappear(): void {
    this.stopPoll();
  }

  private stopPoll(): void {
    if (this.pollTimer !== -1) {
      clearInterval(this.pollTimer);
      this.pollTimer = -1;
    }
  }

  private resolveSubdir(): string {
    return this.instance && this.instance.dataSubdir.length > 0
      ? this.instance.dataSubdir
      : 'userdata14';
  }

  private loadGsfId(): void {
    try {
      const id: string = native.getGsfAndroidId(this.filesDir, this.resolveSubdir());
      if (id && id.length > 0) {
        this.gsfAndroidId = id;
      }
    } catch (_e) {
    }
  }

  private copyGsfId(): void {
    if (this.gsfAndroidId.length === 0) {
      this.onToast(tr(
        '尚未检测到 GSF 设备 ID，请先启动设备并联网约 15 秒',
        'GSF Device ID not detected yet. Start the device with internet access and wait ~15 seconds.',
        this.appLang
      ));
      return;
    }
    try {
      const sysPb: pasteboard.SystemPasteboard = pasteboard.getSystemPasteboard();
      const pd: pasteboard.PasteData = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, this.gsfAndroidId);
      sysPb.setData(pd).then(() => {
        this.onToast(tr(
          `已复制 GSF ID：${this.gsfAndroidId}`,
          `Copied GSF ID: ${this.gsfAndroidId}`,
          this.appLang
        ));
      }).catch(() => {
        this.onToast(tr('复制到剪贴板失败', 'Failed to copy to clipboard', this.appLang));
      });
    } catch (_e) {
      this.onToast(tr('复制到剪贴板失败', 'Failed to copy to clipboard', this.appLang));
    }
  }

  private openInSystemBrowser(): void {
    if (this.gsfAndroidId.length > 0) {
      try {
        const sysPb: pasteboard.SystemPasteboard = pasteboard.getSystemPasteboard();
        const pd: pasteboard.PasteData = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, this.gsfAndroidId);
        sysPb.setData(pd).catch(() => {});
      } catch (_e) {
      }
    }
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const want: Want = {
        action: 'ohos.want.action.viewData',
        entities: ['entity.system.browsable'],
        uri: GMS_UNCERTIFIED_URL,
      };
      ctx.startAbility(want).then(() => {
        this.onToast(this.gsfAndroidId.length > 0
          ? tr(
              '已在系统浏览器打开官方页，GSF ID 已自动复制到剪贴板',
              'Opened registration page in browser; GSF ID copied to clipboard',
              this.appLang
            )
          : tr(
              '已在系统浏览器打开 Google 官方认证页',
              'Opened Google official registration page in browser',
              this.appLang
            ));
      }).catch(() => {
        this.onToast(tr(
          '无法拉起系统浏览器，请直接在当前向导窗口内操作',
          'Could not open system browser. Please continue in the embedded window below.',
          this.appLang
        ));
      });
    } catch (_e) {
      this.onToast(tr(
        '无法拉起系统浏览器，请直接在当前向导窗口内操作',
        'Could not open system browser. Please continue in the embedded window below.',
        this.appLang
      ));
    }
  }

  private isOnUncertifiedPage(url: string): boolean {
    return url.startsWith('https://www.google.com/android/uncertified') ||
      url.startsWith('https://google.com/android/uncertified');
  }

  /**
   * Prefill the visible GSF Android ID text field on google.com/android/uncertified.
   * Deliberately leaves login, reCAPTCHA, and Register submission for direct user interaction.
   */
  private prefillGsfIdInWeb(notifyUser: boolean): void {
    const id: string = this.gsfAndroidId;
    if (id.length === 0 || !/^[0-9]+$/.test(id)) {
      if (notifyUser) {
        this.onToast(tr(
          '尚未检测到 GSF 设备 ID，请先启动设备并等待约 15 秒',
          'GSF Device ID not detected yet. Start the device and wait ~15 seconds.',
          this.appLang
        ));
      }
      return;
    }
    const js: string = `(function(){
      if ((location.hostname !== 'www.google.com' && location.hostname !== 'google.com') ||
          location.pathname.indexOf('/android/uncertified') !== 0) return 'not_page';
      var inputs = document.querySelectorAll('input[name="android_id"], input[name="gsf_id"], input[type="text"], input:not([type])');
      var target = null;
      for (var i = 0; i < inputs.length; i++) {
        var el = inputs[i];
        var t = (el.getAttribute('type') || 'text').toLowerCase();
        if (t === 'email' || t === 'password' || t === 'hidden' || t === 'checkbox' || t === 'submit') continue;
        if (!el.disabled && el.offsetParent !== null) { target = el; break; }
      }
      if (!target) return 'no_input';
      target.focus();
      target.value = '${id}';
      target.dispatchEvent(new Event('input', { bubbles: true }));
      target.dispatchEvent(new Event('change', { bubbles: true }));
      return 'filled';
    })();`;
    try {
      this.webCtrl.runJavaScript(js).then((res: string) => {
        const clean: string = res.replace(/"/g, '');
        if (clean === 'filled') {
          this.prefilledOnce = true;
          if (notifyUser) {
            this.onToast(tr(
              '已自动填入 GSF 设备 ID，请勾选人机验证并点击「注册」',
              'GSF Device ID filled in. Please complete the verification and click "Register".',
              this.appLang
            ));
          }
        } else if (notifyUser) {
          this.onToast(clean === 'not_page'
            ? tr(
                '请先在下方完成 Google 账号登录，跳转到认证页后将自动填入',
                'Sign in to your Google account below first; the ID will be filled automatically afterward.',
                this.appLang
              )
            : tr(
                '页面尚未出现输入框，请稍候再试或点击「复制 ID」手动粘贴',
                'Input box not ready yet. Try again shortly or use "Copy ID" to paste manually.',
                this.appLang
              ));
        }
      }).catch(() => {
      });
    } catch (_e) {
    }
  }

  private async handleCompleteRefresh(): Promise<void> {
    if (this.refreshing) return;
    this.refreshing = true;
    try {
      await this.onRefreshAndRestart();
    } finally {
      this.refreshing = false;
    }
  }

  @Builder
  private headerActionButtons() {
    Flex({
      wrap: FlexWrap.Wrap,
      alignItems: ItemAlign.Center,
      space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.XS, unit: LengthUnit.VP } }
    }) {
      Button(this.checkingIn ? tr('检测中...', 'Checking...', this.appLang) : tr('刷新 ID', 'Refresh ID', this.appLang), { type: ButtonType.Normal })
        .fontSize(FontSize.CAPTION)
        .fontColor($r('sys.color.font_emphasize'))
        .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
        .borderRadius(Radius.SM)
        .height(30)
        .padding({ left: Spacing.MD, right: Spacing.MD })
        .enabled(!this.checkingIn)
        .onClick(() => { this.triggerCheckinAndRefresh(); })

      Button(tr('填入 ID', 'Fill ID', this.appLang), { type: ButtonType.Normal })
        .fontSize(FontSize.CAPTION)
        .fontColor($r('sys.color.font_primary'))
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .borderRadius(Radius.SM)
        .height(30)
        .padding({ left: Spacing.MD, right: Spacing.MD })
        .enabled(this.gsfAndroidId.length > 0)
        .opacity(this.gsfAndroidId.length > 0 ? 1.0 : 0.45)
        .onClick(() => {
          this.loadGsfId();
          this.prefillGsfIdInWeb(true);
        })

      Button(tr('复制 ID', 'Copy ID', this.appLang), { type: ButtonType.Normal })
        .fontSize(FontSize.CAPTION)
        .fontColor($r('sys.color.font_primary'))
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .borderRadius(Radius.SM)
        .height(30)
        .padding({ left: Spacing.MD, right: Spacing.MD })
        .enabled(this.gsfAndroidId.length > 0)
        .opacity(this.gsfAndroidId.length > 0 ? 1.0 : 0.45)
        .onClick(() => { this.copyGsfId(); })

      Button(tr('系统浏览器打开', 'Open in Browser', this.appLang), { type: ButtonType.Normal })
        .fontSize(FontSize.CAPTION)
        .fontColor($r('sys.color.font_primary'))
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .borderRadius(Radius.SM)
        .height(30)
        .padding({ left: Spacing.MD, right: Spacing.MD })
        .onClick(() => { this.openInSystemBrowser(); })
    }
  }

  @Builder
  private footerActionButtons() {
    Flex({
      wrap: FlexWrap.Wrap,
      justifyContent: FlexAlign.End,
      alignItems: ItemAlign.Center,
      space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.XS, unit: LengthUnit.VP } }
    }) {
      Button(tr('关闭', 'Close', this.appLang), { type: ButtonType.Normal })
        .fontSize(FontSize.BODY_MD)
        .fontColor($r('sys.color.font_primary'))
        .backgroundColor($r('sys.color.comp_background_tertiary'))
        .borderRadius(Radius.SM)
        .height(ControlSize.BTN_MD)
        .padding({ left: Spacing.LG, right: Spacing.LG })
        .onClick(() => { this.onClose(); })

      Button(
        this.refreshing
          ? tr('正在刷新并重启...', 'Refreshing & restarting...', this.appLang)
          : (this.isInstanceRunning
            ? tr('已完成注册，刷新并重启', 'Registered — Refresh & Restart', this.appLang)
            : tr('完成', 'Done', this.appLang)),
        { type: ButtonType.Normal }
      )
        .fontSize(FontSize.BODY_MD)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_on_primary'))
        .backgroundColor($r('sys.color.brand'))
        .borderRadius(Radius.SM)
        .height(ControlSize.BTN_MD)
        .padding({ left: Spacing.XL, right: Spacing.XL })
        .enabled(!this.refreshing)
        .onClick(() => {
          if (this.isInstanceRunning) {
            this.handleCompleteRefresh();
          } else {
            this.onClose();
          }
        })
    }
  }

  build() {
    Column({ space: 0 }) {
      // Header bar (responsive wrap on compact widths)
      Column({ space: Spacing.SM }) {
        Row({ space: Spacing.SM }) {
          Column({ space: 2 }) {
            Text(tr('Google Play 设备认证向导', 'Google Play Device Registration', this.appLang))
              .fontSize(FontSize.TITLE_SM)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_primary'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(this.gsfAndroidId.length > 0
              ? tr(`本机 GSF 设备 ID：${this.gsfAndroidId}`, `GSF Device ID: ${this.gsfAndroidId}`, this.appLang)
              : tr('正在等待 Android 设备首次联网生成 GSF 设备 ID...', 'Waiting for Android device to generate GSF Device ID...', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontColor(this.gsfAndroidId.length > 0
                ? $r('sys.color.font_emphasize')
                : $r('sys.color.font_secondary'))
              .maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)

          if (!this.compactLayout) {
            this.headerActionButtons()
          }

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.xmark'))
              .fontSize(IconSize.SM)
              .fontColor([$r('sys.color.icon_secondary')])
          }
          .width(ControlSize.BTN_SM)
          .height(ControlSize.BTN_SM)
          .backgroundColor(Color.Transparent)
          .hoverEffect(HoverEffect.Highlight)
          .onClick(() => { this.onClose(); })
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)

        if (this.compactLayout) {
          this.headerActionButtons()
        }
      }
      .width('100%')
      .padding({
        left: this.compactLayout ? Spacing.LG : Spacing.XL,
        right: Spacing.LG,
        top: Spacing.MD,
        bottom: Spacing.MD
      })
      .backgroundColor($r('sys.color.comp_background_primary'))
      .border({ width: { bottom: 0.6 }, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      // Live 4-item GMS/GSF diagnostic status strip + concise 3-step guide
      Column({ space: Spacing.XS }) {
        Flex({
          wrap: FlexWrap.Wrap,
          alignItems: ItemAlign.Center,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.XS, unit: LengthUnit.VP } }
        }) {
          Text(this.gmsInstalled
            ? tr('✓ GMS 扩展包已安装', '✓ GMS Installed', this.appLang)
            : tr('✕ GMS 扩展包未下载（请前往固件管理下载）', '✕ GMS Not Installed', this.appLang))
            .fontSize(FontSize.MICRO)
            .fontColor(this.gmsInstalled ? $r('sys.color.confirm') : $r('sys.color.warning'))
            .padding({ left: 8, right: 8, top: 2, bottom: 2 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(this.gmsInstalled ? '#1F64BB5C' : '#1FE84026')

          Text(this.isInstanceRunning
            ? tr('✓ 设备运行中', '✓ Device Running', this.appLang)
            : tr('○ 设备未启动', '○ Device Stopped', this.appLang))
            .fontSize(FontSize.MICRO)
            .fontColor(this.isInstanceRunning ? $r('sys.color.confirm') : $r('sys.color.font_secondary'))
            .padding({ left: 8, right: 8, top: 2, bottom: 2 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(this.isInstanceRunning ? '#1F64BB5C' : $r('sys.color.comp_background_tertiary'))

          Text(this.gsfAndroidId.length > 0
            ? tr(`✓ GSF ID 已就绪 (${this.gsfAndroidId})`, `✓ GSF ID Ready (${this.gsfAndroidId})`, this.appLang)
            : tr('○ 等待生成 GSF ID（需设备可访问 Google）', '○ Waiting for GSF ID (needs Google network)', this.appLang))
            .fontSize(FontSize.MICRO)
            .fontColor(this.gsfAndroidId.length > 0 ? $r('sys.color.font_emphasize') : $r('sys.color.alert'))
            .padding({ left: 8, right: 8, top: 2, bottom: 2 })
            .borderRadius(Radius.BADGE)
            .backgroundColor(this.gsfAndroidId.length > 0 ? $r('sys.color.comp_emphasize_tertiary') : '#1FED6F21')
        }
        .width('100%')

        Row({ space: Spacing.SM }) {
          Text(tr(
            '① 在下方登录 Google 账号  →  ② 跳转认证页后会自动填入 GSF ID，请勾选人机验证并点「注册」  →  ③ 点击右下角刷新重启',
            '1. Sign in to Google below  →  2. GSF ID fills automatically; verify & click "Register"  →  3. Click Refresh & Restart',
            this.appLang
          ))
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_secondary'))
            .layoutWeight(1)
          if (this.pageLoading) {
            LoadingProgress()
              .width(16)
              .height(16)
              .color($r('sys.color.brand'))
          }
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
      }
      .width('100%')
      .padding({
        left: this.compactLayout ? Spacing.LG : Spacing.XL,
        right: this.compactLayout ? Spacing.LG : Spacing.XL,
        top: Spacing.SM,
        bottom: Spacing.SM
      })
      .backgroundColor($r('sys.color.comp_background_secondary'))
      .border({ width: { bottom: 0.5 }, color: $r('sys.color.comp_divider') })
      .alignItems(HorizontalAlign.Start)

      // Embedded visible Google official registration page
      Web({ src: GMS_UNCERTIFIED_URL, controller: this.webCtrl })
        .javaScriptAccess(true)
        .domStorageAccess(true)
        .onControllerAttached(() => {
          try {
            this.webCtrl.setCustomUserAgent(CHROME_DESKTOP_UA);
          } catch (_e) {
          }
        })
        .onPageBegin(() => {
          this.pageLoading = true;
        })
        .onPageEnd((ev: OnPageEndEvent) => {
          this.pageLoading = false;
          this.currentUrl = ev.url ?? '';
          this.loadGsfId();
          if (this.isOnUncertifiedPage(this.currentUrl) && this.gsfAndroidId.length > 0) {
            this.prefillGsfIdInWeb(false);
          }
        })
        .width('100%')
        .layoutWeight(1)
        .backgroundColor('#FFFFFF')

      // Footer bar (stacks cleanly on compact widths so nothing clips)
      if (this.compactLayout) {
        Column({ space: Spacing.SM }) {
          Text(this.prefilledOnce
            ? tr(
                '已自动预填 GSF ID：完成页面上的「注册」后，点击下方按钮刷新 Play 服务并重启设备即可生效。',
                'GSF ID prefilled: after clicking "Register" on the page, tap below to refresh Play Services and restart.',
                this.appLang
              )
            : tr(
                '提示：如果页面加载较慢或已在系统浏览器登录账号，可点上方「系统浏览器打开」完成注册后回来点刷新。',
                'Tip: If the page loads slowly, tap "Open in Browser" above to register, then return here and refresh.',
                this.appLang
              ))
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_secondary'))
            .width('100%')

          Row() {
            Blank()
            this.footerActionButtons()
          }
          .width('100%')
        }
        .width('100%')
        .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.MD, bottom: Spacing.MD })
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: { top: 0.6 }, color: $r('sys.color.comp_divider') })
      } else {
        Flex({
          wrap: FlexWrap.Wrap,
          justifyContent: FlexAlign.SpaceBetween,
          alignItems: ItemAlign.Center,
          space: { main: { value: Spacing.MD, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          Text(this.prefilledOnce
            ? tr(
                '已自动预填 GSF ID：完成页面上的「注册」后，点击右侧按钮刷新 Play 服务并重启设备即可生效。',
                'GSF ID prefilled: after clicking "Register" on the page, click Refresh & Restart to apply.',
                this.appLang
              )
            : tr(
                '提示：如果内嵌页加载较慢或已在系统浏览器登录谷歌账号，可点右上角「系统浏览器打开」完成注册后回来点刷新。',
                'Tip: If the embedded page loads slowly, use "Open in Browser" above to register, then return here and refresh.',
                this.appLang
              ))
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_secondary'))
            .layoutWeight(1)
            .constraintSize({ minWidth: 220 })

          this.footerActionButtons()
        }
        .width('100%')
        .padding({ left: Spacing.XL, right: Spacing.XL, top: Spacing.MD, bottom: Spacing.MD })
        .backgroundColor($r('sys.color.comp_background_primary'))
        .border({ width: { top: 0.6 }, color: $r('sys.color.comp_divider') })
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor($r('sys.color.comp_background_primary'))
  }
}
