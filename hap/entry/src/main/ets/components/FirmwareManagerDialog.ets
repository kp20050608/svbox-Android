import { common } from '@kit.AbilityKit';
import { picker } from '@kit.CoreFileKit';
import { LengthUnit } from '@kit.ArkUI';
import {
  ControlSize,
  FontSize,
  IconSize,
  Motion,
  Radius,
  Spacing
} from '../common/DesignTokens';
import { getHostCapability, isPhoneStandaloneOnlyMode } from '../common/DeviceProfile';
import { getAppLang, tr } from '../common/I18n';
import {
  ImageDownloadProgress,
  ImageItemStatus,
  imageManager
} from '../common/ImageManager';
import { DeviceInstance, formatDiskSize, normalizeBaseImageId } from '../model/InstanceModel';

function emptyFwStatus(id: string, supports32Bit: boolean): ImageItemStatus {
  return {
    id: id,
    installed: false,
    installedPath: '',
    installedMb: 0,
    canDeleteInstalled: false,
    hasArchive: false,
    archivePath: '',
    archiveMb: 0,
    supports32Bit: supports32Bit,
  };
}

@Component
struct FirmwareCardItem {
  itemId: string = '';
  title: string = '';
  desc: string = '';
  archTag: string = '';
  estLabel: string = '';
  @Prop installed: boolean = false;
  @Prop installedMb: number = 0;
  @Prop canDeleteInstalled: boolean = false;
  @Prop refDeviceCount: number = 0;
  @Prop isHighlighted: boolean = false;
  @Prop isActive: boolean = false;
  @Prop anyBusy: boolean = false;
  @Prop progressPct: number = 0;
  @Prop receivedMb: number = 0;
  @Prop totalMb: number = 0;
  @Prop detailText: string = '';
  @StorageProp('appLang') appLang: string = getAppLang();

  onDownload: () => void = (): void => {};
  onImportLocal: () => void = (): void => {};
  onDelete: () => void = (): void => {};
  onCancel: () => void = (): void => {};
  showDownload: boolean = true;
  showImportLocal: boolean = true;
  importLocalLabel: string = '';
  deleteLabel: string = '';

  build() {
    Column({ space: Spacing.SM }) {
      Row({ space: Spacing.SM }) {
        Column({ space: 4 }) {
          Flex({
            wrap: FlexWrap.Wrap,
            alignItems: ItemAlign.Center,
            space: { main: { value: Spacing.XS, unit: LengthUnit.VP }, cross: { value: Spacing.XS, unit: LengthUnit.VP } }
          }) {
            Text(this.title)
              .fontSize(FontSize.BODY_LG)
              .fontWeight(FontWeight.Bold)
              .fontColor($r('sys.color.font_primary'))
            Text(this.archTag)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
              .padding({ left: 6, right: 6, top: 2, bottom: 2 })
              .borderRadius(Radius.BADGE)
              .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            if (this.installed) {
              Text(this.installedMb > 0.05
                ? tr(`已安装 · ${formatDiskSize(this.installedMb, this.appLang)}`, `Installed · ${formatDiskSize(this.installedMb, this.appLang)}`, this.appLang)
                : tr('已安装', 'Installed', this.appLang))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.confirm'))
                .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor('#1F64BB5C')
            } else {
              Text(tr(`未安装 · ${this.estLabel}`, `Not Installed · ${this.estLabel}`, this.appLang))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.alert'))
                .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor('#1FED6F21')
            }
            if (this.installed && this.refDeviceCount > 0) {
              Text(tr(`${this.refDeviceCount} 台设备使用中`, `${this.refDeviceCount} device(s)`, this.appLang))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_secondary'))
                .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_background_tertiary'))
            }
          }

          Text(this.desc)
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .lineHeight(17)
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)
      }
      .width('100%')

      if (this.isActive) {
        Column({ space: Spacing.XS }) {
          Row({ space: Spacing.SM }) {
            Text(this.detailText)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
              .layoutWeight(1)
              .maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            if (this.totalMb > 0) {
              Text(`${this.receivedMb.toFixed(1)} / ${this.totalMb.toFixed(0)} MB`)
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_secondary'))
                .flexShrink(0)
            }
            Button(tr('取消', 'Cancel', this.appLang), { type: ButtonType.Normal })
              .height(24)
              .padding({ left: 8, right: 8 })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.warning'))
              .backgroundColor(Color.Transparent)
              .onClick((): void => {
                this.onCancel();
              })
          }
          .width('100%')

          Progress({ value: this.progressPct, total: 100, type: ProgressType.Linear })
            .width('100%')
            .height(5)
            .color($r('sys.color.brand'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
        }
        .width('100%')
        .padding({ top: 4 })
      } else {
        Flex({
          wrap: FlexWrap.Wrap,
          alignItems: ItemAlign.Center,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
        }) {
          if (this.showDownload) {
            Button(
              this.installed
                ? tr('重新下载校验', 'Re-download & Verify', this.appLang)
                : tr('一键下载安装', 'Download & Install', this.appLang),
              { type: ButtonType.Capsule }
            )
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.installed ? $r('sys.color.font_primary') : $r('sys.color.font_on_primary'))
              .backgroundColor(this.installed ? $r('sys.color.comp_background_tertiary') : $r('sys.color.brand'))
              .enabled(!this.anyBusy)
              .opacity(!this.anyBusy ? 1.0 : 0.45)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick((): void => {
                this.onDownload();
              })
          }

          if (this.showImportLocal) {
            Button(
              this.importLocalLabel.length > 0
                ? this.importLocalLabel
                : tr('从本地导入 (.tar/.tar.gz)', 'Import Local (.tar/.tar.gz)', this.appLang),
              { type: ButtonType.Capsule }
            )
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontWeight(!this.showDownload && !this.installed ? FontWeight.Medium : FontWeight.Normal)
              .fontColor(!this.showDownload && !this.installed ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
              .backgroundColor(!this.showDownload && !this.installed ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
              .enabled(!this.anyBusy)
              .opacity(!this.anyBusy ? 1.0 : 0.45)
              .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
              .onClick((): void => {
                this.onImportLocal();
              })
          }

          if (this.installed && this.canDeleteInstalled) {
            Button(
              this.deleteLabel.length > 0 ? this.deleteLabel : tr('删除固件', 'Delete Firmware', this.appLang),
              { type: ButtonType.Capsule }
            )
              .height(ControlSize.BTN_SM)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.CAPTION)
              .fontColor($r('sys.color.warning'))
              .backgroundColor('#1AE84026')
              .enabled(!this.anyBusy)
              .opacity(this.refDeviceCount > 0 ? 0.55 : (!this.anyBusy ? 1.0 : 0.45))
              .onClick((): void => {
                this.onDelete();
              })
          }
        }
        .width('100%')
      }
    }
    .width('100%')
    .padding(Spacing.LG)
    .borderRadius(Radius.CARD)
    .backgroundColor($r('sys.color.comp_background_primary'))
    .border({
      width: this.isHighlighted && !this.installed ? 1.5 : 0.6,
      color: this.isHighlighted && !this.installed ? $r('sys.color.brand') : $r('sys.color.comp_divider')
    })
    .alignItems(HorizontalAlign.Start)
  }
}

@Component
export struct FirmwareManagerSheet {
  filesDir: string = '';
  androidDir: string = '';
  @Prop instances: DeviceInstance[] = [];
  @Prop highlightItemId: string = '';
  @Prop promptDeviceName: string = '';
  onClose: () => void = (): void => {};
  onToast: (msg: string) => void = (_msg: string): void => {};
  onFirmwareChanged: () => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();
  @State private status64: ImageItemStatus = emptyFwStatus('redroid14', false);
  @State private status3264: ImageItemStatus = emptyFwStatus('redroid14_3264', true);
  @State private statusGoogle: ImageItemStatus = emptyFwStatus('aosp14_play', false);
  @State private statusGmsFull: ImageItemStatus = emptyFwStatus('gms_full', false);
  @State private statusMicrog: ImageItemStatus = emptyFwStatus('gms_microg', false);
  @State private probing: boolean = false;
  @State private activeId: string = '';
  @State private progressPct: number = 0;
  @State private receivedMb: number = 0;
  @State private totalMb: number = 0;
  @State private detailText: string = '';
  @State private isPhoneHspMode: boolean = false;

  aboutToAppear(): void {
    this.isPhoneHspMode = isPhoneStandaloneOnlyMode(getHostCapability(this.filesDir));
    this.refreshStatuses();
  }

  private countDevicesUsing(itemId: string): number {
    let cnt: number = 0;
    for (let i: number = 0; i < this.instances.length; i++) {
      if (itemId === 'gms_full') {
        if (this.instances[i].gmsMode === 'full') cnt++;
      } else if (itemId === 'gms_microg') {
        if (this.instances[i].gmsMode === 'microg') cnt++;
      } else {
        const imgId: string = normalizeBaseImageId(this.instances[i].baseImageId);
        if (imgId === itemId) {
          cnt++;
        }
      }
    }
    return cnt;
  }

  private async refreshStatuses(): Promise<void> {
    if (this.filesDir.length === 0) return;
    this.probing = true;
    try {
      this.status64 = await imageManager.probeItemStatus('redroid14', this.filesDir, this.androidDir);
      this.status3264 = await imageManager.probeItemStatus('redroid14_3264', this.filesDir, this.androidDir);
      this.statusGoogle = await imageManager.probeItemStatus('aosp14_play', this.filesDir, this.androidDir);
      this.statusGmsFull = await imageManager.probeItemStatus('gms_full', this.filesDir, this.androidDir);
      this.statusMicrog = await imageManager.probeItemStatus('gms_microg', this.filesDir, this.androidDir);
    } catch (_e) {
    } finally {
      this.probing = false;
    }
  }

  private async handleDownload(itemId: string): Promise<void> {
    if (this.filesDir.length === 0 || this.activeId.length > 0) return;
    this.activeId = itemId;
    this.progressPct = 0;
    this.receivedMb = 0;
    this.totalMb = 0;
    this.detailText = tr('正在连接高速下载节点...', 'Connecting to high-speed mirror...', this.appLang);

    const res: string = await imageManager.downloadAndInstall(
      itemId,
      this.filesDir,
      this.androidDir,
      false,
      (p: ImageDownloadProgress): void => {
        this.progressPct = p.percent;
        this.receivedMb = p.receivedMb;
        this.totalMb = p.totalMb;
        this.detailText = p.detail;
      }
    );

    this.activeId = '';
    await this.refreshStatuses();
    this.onFirmwareChanged();

    if (res === 'OK') {
      const isGms: boolean = itemId === 'gms_full' || itemId === 'gms_microg';
      this.onToast(isGms
        ? tr('Google 服务扩展包安装完成，可在设备设置中启用', 'Google Services add-on installed. Enable it in Device Settings.', this.appLang)
        : tr('系统固件安装完成，现在可以启动设备了', 'Firmware installed. You can now start your device.', this.appLang));
    } else if (res === 'CANCELLED') {
      this.onToast(tr('已取消下载', 'Download cancelled', this.appLang));
    } else {
      this.onToast(res.replace('ERR:', ''));
    }
  }

  private async handleImportLocal(itemId: string): Promise<void> {
    if (this.filesDir.length === 0 || this.activeId.length > 0) return;
    try {
      const ctx: common.UIAbilityContext = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
      const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 1;
      const isGmsFull: boolean = itemId === 'gms_full';
      const isMicrog: boolean = itemId === 'gms_microg';
      if (isGmsFull) {
        opts.fileSuffixFilters = [tr('GMS 扩展包|.zip,.tar,.gz,.tgz', 'GMS Add-on|.zip,.tar,.gz,.tgz', this.appLang)];
      } else if (isMicrog) {
        opts.fileSuffixFilters = [tr('microG 扩展包|.zip,.apk,.tar,.gz,.tgz', 'microG Add-on|.zip,.apk,.tar,.gz,.tgz', this.appLang)];
      } else {
        opts.fileSuffixFilters = [tr('系统固件包|.tar,.gz,.tgz,.zip', 'Firmware Package|.tar,.gz,.tgz,.zip', this.appLang)];
      }
      const uris: string[] = await docPicker.select(opts);
      if (!uris || uris.length === 0 || !uris[0]) {
        return;
      }
      this.activeId = itemId;
      this.progressPct = 5;
      this.receivedMb = 0;
      this.totalMb = 0;
      this.detailText = (isGmsFull || isMicrog)
        ? tr('正在读取本地扩展包...', 'Reading local add-on package...', this.appLang)
        : tr('正在读取本地固件包...', 'Reading local firmware package...', this.appLang);
      const res: string = await imageManager.importLocalFirmware(
        itemId,
        uris[0],
        this.filesDir,
        (p: ImageDownloadProgress): void => {
          this.progressPct = p.percent;
          this.receivedMb = p.receivedMb;
          this.totalMb = p.totalMb;
          this.detailText = p.detail;
        }
      );
      this.activeId = '';
      await this.refreshStatuses();
      this.onFirmwareChanged();
      if (res === 'OK') {
        this.onToast((isGmsFull || isMicrog)
          ? tr('Google 服务扩展包本地导入完成，可在设备设置中启用', 'Google Services add-on imported. Enable it in Device Settings.', this.appLang)
          : tr('本地固件导入完成，现在可以启动设备了', 'Local firmware imported. You can now start your device.', this.appLang));
      } else {
        this.onToast(res.replace('ERR:', ''));
      }
    } catch (e) {
      this.activeId = '';
      this.onToast(tr(`选择文件失败：${String(e)}`, `Failed to pick file: ${String(e)}`, this.appLang));
    }
  }

  private async handleDelete(st: ImageItemStatus): Promise<void> {
    if (this.activeId.length > 0) return;
    if (st.id !== 'aosp14_play' && st.id !== 'gms_full' && st.id !== 'gms_microg') {
      const refs: number = this.countDevicesUsing(st.id);
      if (refs > 0) {
        this.onToast(tr(
          `当前有 ${refs} 台设备正在使用此固件，请先删除对应设备后再删除固件`,
          `${refs} device(s) still use this firmware. Please delete those device(s) first.`,
          this.appLang
        ));
        return;
      }
    }
    const ok: boolean = await imageManager.deleteInstalled(st, this.filesDir);
    await this.refreshStatuses();
    this.onFirmwareChanged();
    const isGms: boolean = st.id === 'gms_full' || st.id === 'gms_microg';
    this.onToast(ok
      ? (isGms ? tr('已清理 Google 服务扩展包', 'Google Services add-on removed', this.appLang) : tr('已清理系统固件', 'Firmware removed', this.appLang))
      : tr('清理失败', 'Failed to remove package', this.appLang));
  }

  build() {
    Column() {
      Row() {
        Column({ space: 2 }) {
          Text(this.isPhoneHspMode
            ? tr('Google 服务扩展包管理', 'Google Services Add-ons', this.appLang)
            : tr('系统固件与 Google 服务管理', 'Firmware & Google Services', this.appLang))
            .fontSize(FontSize.TITLE_SM)
            .fontWeight(FontWeight.Bold)
            .fontColor($r('sys.color.font_primary'))
          Text(this.isPhoneHspMode
            ? tr(
                'Android 14 核心系统已内置签名就绪；此处可在线下载或本地导入 GMS / microG 扩展包',
                'Android 14 core is built-in and pre-signed; download or locally import GMS / microG add-ons below',
                this.appLang
              )
            : tr(
                '统一管理 Android 14 系统固件与 GMS / microG 扩展包的下载、校验与清理',
                'Manage downloads, verification, and cleanup of Android 14 firmware and GMS / microG add-ons',
                this.appLang
              ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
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
      .padding({ left: Spacing.XL, right: Spacing.XL, top: Spacing.LG, bottom: Spacing.MD })

      Divider().color($r('sys.color.comp_divider')).opacity(0.35)

      Scroll() {
        Column({ space: Spacing.MD }) {
          if (this.promptDeviceName.length > 0) {
            Row({ space: Spacing.SM }) {
              SymbolGlyph($r('sys.symbol.info_circle_fill'))
                .fontSize(IconSize.SM)
                .fontColor([$r('sys.color.icon_emphasize')])
              Text(tr(
                `「${this.promptDeviceName}」尚未安装系统固件，请点击下方「一键下载安装」或从本地导入后再启动设备。`,
                `"${this.promptDeviceName}" requires Android firmware first. Download or import below before starting.`,
                this.appLang
              ))
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.font_emphasize'))
                .layoutWeight(1)
                .lineHeight(18)
            }
            .width('100%')
            .padding(Spacing.MD)
            .borderRadius(Radius.MD)
            .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            .transition(Motion.pillPopTransition())
          }

          if (this.isPhoneHspMode) {
            Row({ space: Spacing.SM }) {
              SymbolGlyph($r('sys.symbol.checkmark_circle_fill'))
                .fontSize(IconSize.MD)
                .fontColor(['#19A957'])
              Column({ space: 2 }) {
                Text(tr('Android 14 内置系统镜像 · 已就绪', 'Built-in Android 14 Core · Ready', this.appLang))
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '手机版已内置签名系统运行环境，无需额外下载系统固件；下方按需安装 Google 服务扩展包即可。',
                  'Pre-signed Android 14 core is bundled with Phone Mode — no base firmware download needed. Install optional Google Services below.',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_secondary'))
                  .lineHeight(17)
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)
            }
            .width('100%')
            .padding(Spacing.MD)
            .borderRadius(Radius.CARD)
            .backgroundColor('#1219A957')
            .border({ width: 0.6, color: '#3319A957' })
          } else {
            FirmwareCardItem({
              itemId: 'redroid14',
              title: tr('Android 14 标准版', 'Android 14 Standard', this.appLang),
              desc: tr(
                '默认设备推荐固件：轻量纯净 64 位，原生硬件图形加速，内存占用更低、启动更快。',
                'Recommended default firmware: lightweight 64-bit with hardware graphics acceleration, lower RAM usage, and faster boot.',
                this.appLang
              ),
              archTag: tr('64 位', '64-bit', this.appLang),
              estLabel: tr('约 643 MB', '~643 MB', this.appLang),
              installed: this.status64.installed,
              installedMb: this.status64.installedMb,
              canDeleteInstalled: this.status64.canDeleteInstalled,
              refDeviceCount: this.countDevicesUsing('redroid14'),
              isHighlighted: this.highlightItemId === 'redroid14',
              isActive: this.activeId === 'redroid14',
              anyBusy: this.activeId.length > 0,
              progressPct: this.progressPct,
              receivedMb: this.receivedMb,
              totalMb: this.totalMb,
              detailText: this.detailText,
              onDownload: (): void => { this.handleDownload('redroid14'); },
              onImportLocal: (): void => { this.handleImportLocal('redroid14'); },
              onDelete: (): void => { this.handleDelete(this.status64); },
              onCancel: (): void => { imageManager.cancelActiveDownload(); }
            })

            FirmwareCardItem({
              itemId: 'redroid14_3264',
              title: tr('Android 14 兼容版', 'Android 14 Compatible', this.appLang),
              desc: tr(
                '同时兼容 32 位与 64 位应用及游戏，适合运行较老的 32 位手游与经典应用。',
                'Supports both 32-bit and 64-bit apps and games, ideal for legacy 32-bit titles.',
                this.appLang
              ),
              archTag: tr('32/64 位', '32/64-bit', this.appLang),
              estLabel: tr('约 763 MB', '~763 MB', this.appLang),
              installed: this.status3264.installed,
              installedMb: this.status3264.installedMb,
              canDeleteInstalled: this.status3264.canDeleteInstalled,
              refDeviceCount: this.countDevicesUsing('redroid14_3264'),
              isHighlighted: this.highlightItemId === 'redroid14_3264',
              isActive: this.activeId === 'redroid14_3264',
              anyBusy: this.activeId.length > 0,
              progressPct: this.progressPct,
              receivedMb: this.receivedMb,
              totalMb: this.totalMb,
              detailText: this.detailText,
              onDownload: (): void => { this.handleDownload('redroid14_3264'); },
              onImportLocal: (): void => { this.handleImportLocal('redroid14_3264'); },
              onDelete: (): void => { this.handleDelete(this.status3264); },
              onCancel: (): void => { imageManager.cancelActiveDownload(); }
            })
          }

          Text(tr('Google 服务扩展包（可选）', 'Google Services Add-ons (Optional)', this.appLang))
            .fontSize(FontSize.CAPTION)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_secondary'))
            .width('100%')
            .padding({ top: Spacing.SM })

          FirmwareCardItem({
            itemId: 'gms_full',
            title: tr('完整 GMS（Google Play 服务与商店）', 'Full GMS (Google Play Services & Store)', this.appLang),
            desc: tr(
              '官方 MindTheGapps 14 完整框架与 Google Play 商店，支持登录 Google 账号与内购，按设备独立隔离开关。',
              'Official MindTheGapps 14 with Google Play Store & Play Services, isolated per device.',
              this.appLang
            ),
            archTag: tr('完整框架', 'Full GMS', this.appLang),
            estLabel: tr('约 412 MB', '~412 MB', this.appLang),
            installed: this.statusGmsFull.installed,
            installedMb: this.statusGmsFull.installedMb,
            canDeleteInstalled: this.statusGmsFull.canDeleteInstalled,
            refDeviceCount: this.countDevicesUsing('gms_full'),
            isHighlighted: this.highlightItemId === 'gms_full',
            isActive: this.activeId === 'gms_full',
            anyBusy: this.activeId.length > 0,
            progressPct: this.progressPct,
            receivedMb: this.receivedMb,
            totalMb: this.totalMb,
            detailText: this.detailText,
            showDownload: imageManager.isGmsOnlineDownloadEnabled(),
            showImportLocal: true,
            importLocalLabel: tr('从本地导入 (.zip/.tar.gz)', 'Import Local (.zip/.tar.gz)', this.appLang),
            deleteLabel: tr('删除扩展包', 'Delete Add-on', this.appLang),
            onDownload: (): void => { this.handleDownload('gms_full'); },
            onImportLocal: (): void => { this.handleImportLocal('gms_full'); },
            onDelete: (): void => { this.handleDelete(this.statusGmsFull); },
            onCancel: (): void => { imageManager.cancelActiveDownload(); }
          })

          FirmwareCardItem({
            itemId: 'gms_microg',
            title: tr('轻量 microG（实验性 · 开源兼容框架）', 'Lightweight microG (Experimental)', this.appLang),
            desc: tr(
              '开源轻量 Google API 兼容层，内存占用更低；注：部分依赖签名伪装的接口仍在补齐中，日常使用 Google Play 推荐上方「完整 GMS」。',
              'Lightweight open-source Google API layer with low RAM usage. Note: full signature-spoofing support is still in progress; Full GMS above is recommended for Google Play.',
              this.appLang
            ),
            archTag: tr('实验性', 'Experimental', this.appLang),
            estLabel: tr('约 108 MB', '~108 MB', this.appLang),
            installed: this.statusMicrog.installed,
            installedMb: this.statusMicrog.installedMb,
            canDeleteInstalled: this.statusMicrog.canDeleteInstalled,
            refDeviceCount: this.countDevicesUsing('gms_microg'),
            isHighlighted: this.highlightItemId === 'gms_microg',
            isActive: this.activeId === 'gms_microg',
            anyBusy: this.activeId.length > 0,
            progressPct: this.progressPct,
            receivedMb: this.receivedMb,
            totalMb: this.totalMb,
            detailText: this.detailText,
            showDownload: imageManager.isGmsOnlineDownloadEnabled(),
            showImportLocal: true,
            importLocalLabel: tr('从本地导入 (.zip/.apk)', 'Import Local (.zip/.apk)', this.appLang),
            deleteLabel: tr('删除扩展包', 'Delete Add-on', this.appLang),
            onDownload: (): void => { this.handleDownload('gms_microg'); },
            onImportLocal: (): void => { this.handleImportLocal('gms_microg'); },
            onDelete: (): void => { this.handleDelete(this.statusMicrog); },
            onCancel: (): void => { imageManager.cancelActiveDownload(); }
          })

          if (this.statusGoogle.installed) {
            Row({ space: Spacing.MD }) {
              Column({ space: 4 }) {
                Text(tr(
                  `旧版预览镜像残留（${formatDiskSize(this.statusGoogle.installedMb, this.appLang)}）`,
                  `Legacy Preview Image Cache (${formatDiskSize(this.statusGoogle.installedMb, this.appLang)})`,
                  this.appLang
                ))
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_primary'))
                Text(tr(
                  '旧版 Google Play 预览固件已下线，请使用上方「标准版 / 兼容版」并在设备设置中启用 GMS/microG；可安全清理此残留释放空间。',
                  'Legacy preview image is deprecated. Use Standard/Compatible above with GMS/microG add-on; you may safely remove this cache.',
                  this.appLang
                ))
                  .fontSize(FontSize.MICRO)
                  .fontColor($r('sys.color.font_tertiary'))
                  .lineHeight(17)
              }
              .alignItems(HorizontalAlign.Start)
              .layoutWeight(1)

              Button(tr('清理残留', 'Clean Up', this.appLang), { type: ButtonType.Capsule })
                .height(ControlSize.BTN_SM)
                .padding({ left: Spacing.MD, right: Spacing.MD })
                .fontSize(FontSize.CAPTION)
                .fontColor($r('sys.color.warning'))
                .backgroundColor('#1AE84026')
                .enabled(this.activeId.length === 0)
                .onClick((): void => {
                  this.handleDelete(this.statusGoogle);
                })
            }
            .width('100%')
            .padding(Spacing.LG)
            .borderRadius(Radius.CARD)
            .backgroundColor($r('sys.color.comp_background_primary'))
            .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          }

          Text(this.isPhoneHspMode
            ? tr(
                '安装后的 Google 服务扩展包会供本机所有启用 GMS 的设备共用，无需重复下载；离线或国内网络环境可直接通过「从本地导入」载入 MindTheGapps 14 (.zip) 或预组装 .tar.gz 包。',
                'Installed Google Services add-ons are shared across devices. For offline setups, use "Import Local" to load MindTheGapps 14 (.zip) or pre-assembled .tar.gz archives.',
                this.appLang
              )
            : tr(
                '下载完成后固件与扩展包会供本机所有同版本设备共用，无需重复下载；删除固件前需先删除使用该固件的设备；离线环境也可通过「从本地导入」载入 .tar/.tar.gz/.zip 固件或 GMS 扩展包。',
                'Downloaded firmware and add-ons are shared across matching devices. Remove devices using a firmware before deleting it. Offline .tar/.tar.gz/.zip packages can also be imported locally.',
                this.appLang
              ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .lineHeight(17)
        }
        .width('100%')
        .padding({ left: Spacing.XL, right: Spacing.XL, top: Spacing.MD, bottom: Spacing.XXL + Spacing.MD })
      }
      .width('100%')
      .layoutWeight(1)
      .align(Alignment.TopStart)
      .scrollBar(BarState.Auto)
      .scrollBarWidth(3)
      .scrollBarColor($r('sys.color.comp_divider'))
    }
    .width('100%')
    .height('100%')
  }
}
