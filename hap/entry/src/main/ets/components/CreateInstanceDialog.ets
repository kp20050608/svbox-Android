import { LengthUnit } from '@kit.ArkUI';
import {
  ControlSize,
  FontSize,
  IconSize,
  Motion,
  Radius,
  Spacing
} from '../common/DesignTokens';
import {
  ImageDownloadProgress,
  ImageItemStatus,
  imageManager
} from '../common/ImageManager';
import { getAppLang, tr } from '../common/I18n';
import { getHostCapability, isPhoneStandaloneOnlyMode, supportsFreeformAppWindow } from '../common/DeviceProfile';
import { CreateInstanceOptions, DISK_SIZE_OPTIONS_GB, formatDiskSize } from '../model/InstanceModel';

@Component
struct CreateSegmentChip {
  @Prop label: string = '';
  @Prop active: boolean = false;
  onTap: () => void = (): void => {};

  build() {
    Button({ type: ButtonType.Normal }) {
      Text(this.label)
        .fontSize(FontSize.CAPTION)
        .fontWeight(this.active ? FontWeight.Medium : FontWeight.Normal)
        .fontColor(this.active ? $r('sys.color.font_on_primary') : $r('sys.color.font_primary'))
    }
    .height(ControlSize.BTN_SM)
    .padding({ left: Spacing.MD, right: Spacing.MD })
    .borderRadius(Radius.CAPSULE)
    .backgroundColor(this.active ? $r('sys.color.brand') : $r('sys.color.comp_background_tertiary'))
    .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
    .onClick(() => {
      this.onTap();
    })
  }
}

function emptyImageStatus(id: string, supports32Bit: boolean): ImageItemStatus {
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
struct ImageDownloadCard {
  @StorageProp('appLang') appLang: string = getAppLang();

  @Prop title: string = '';
  @Prop desc: string = '';
  @Prop archTag: string = '';
  @Prop supports32Bit: boolean = false;
  @Prop gmsTag: string = '';
  @Prop estSizeLabel: string = '';
  @Prop selected: boolean = false;
  @Prop installed: boolean = false;
  @Prop canDeleteInstalled: boolean = false;
  @Prop installedMb: number = 0;
  @Prop hasArchive: boolean = false;
  @Prop archiveMb: number = 0;
  @Prop isDownloading: boolean = false;
  @Prop isAnyDownloading: boolean = false;
  @Prop downloadPercent: number = 0;
  @Prop downloadDetail: string = '';
  @Prop downloadReceivedMb: number = 0;
  @Prop downloadTotalMb: number = 0;

  onSelect: () => void = (): void => {};
  onDownload: () => void = (): void => {};
  onCancel: () => void = (): void => {};
  onDeleteArchive: () => void = (): void => {};
  onDeleteInstalled: () => void = (): void => {};

  private formatSizeTag(mb: number): string {
    if (mb <= 0.05) return '';
    return formatDiskSize(mb, this.appLang);
  }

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
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.selected ? $r('sys.color.font_emphasize') : $r('sys.color.font_primary'))

            if (this.archTag.length > 0) {
              Text(this.archTag)
                .fontSize(FontSize.MICRO)
                .fontWeight(FontWeight.Medium)
                .fontColor(this.supports32Bit ? $r('sys.color.font_emphasize') : $r('sys.color.font_secondary'))
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .borderRadius(Radius.BADGE)
                .backgroundColor(this.supports32Bit
                  ? $r('sys.color.comp_emphasize_tertiary')
                  : $r('sys.color.comp_background_tertiary'))
            }

            if (this.gmsTag.length > 0) {
              Text(this.gmsTag)
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_secondary'))
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_background_tertiary'))
            }

            if (this.installed) {
              Text(
                this.installedMb > 0.05
                  ? `${tr('已就绪', 'Ready', this.appLang)} · ${this.formatSizeTag(this.installedMb)}`
                  : tr('已就绪', 'Ready', this.appLang)
              )
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.confirm'))
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_background_tertiary'))
            } else if (this.hasArchive) {
              Text(`${tr('已缓存安装包', 'Cached Package', this.appLang)} · ${this.formatSizeTag(this.archiveMb)}`)
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_emphasize'))
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_emphasize_tertiary'))
            } else {
              Text(`${tr('未下载', 'Not Downloaded', this.appLang)} · ${this.estSizeLabel}`)
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .borderRadius(Radius.BADGE)
                .backgroundColor($r('sys.color.comp_background_tertiary'))
            }
          }

          Text(this.desc)
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .lineHeight(16)
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)

        if (this.selected) {
          SymbolGlyph($r('sys.symbol.checkmark_circle_fill'))
            .fontSize(IconSize.SM)
            .fontColor([$r('sys.color.icon_emphasize')])
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Top)

      if (this.isDownloading) {
        Column({ space: Spacing.XS }) {
          Row({ space: Spacing.SM }) {
            Text(this.downloadDetail)
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_emphasize'))
              .layoutWeight(1)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            if (this.downloadTotalMb > 0) {
              Text(`${this.downloadReceivedMb.toFixed(1)} / ${this.downloadTotalMb.toFixed(0)} MB`)
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_secondary'))
            }
            Button(tr('取消', 'Cancel', this.appLang), { type: ButtonType.Normal })
              .height(24)
              .padding({ left: Spacing.SM, right: Spacing.SM })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.warning'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .borderRadius(Radius.SM)
              .onClick(() => {
                this.onCancel();
              })
          }
          .width('100%')
          .alignItems(VerticalAlign.Center)

          Progress({ value: this.downloadPercent, total: 100, type: ProgressType.Linear })
            .width('100%')
            .height(4)
            .color($r('sys.color.brand'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
        }
        .width('100%')
      } else {
        Flex({
          wrap: FlexWrap.Wrap,
          space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.XS, unit: LengthUnit.VP } }
        }) {
          if (!this.installed) {
            Button(
              this.hasArchive
                ? tr('解压本地安装包', 'Extract Local Package', this.appLang)
                : tr('下载并安装', 'Download & Install', this.appLang),
              { type: ButtonType.Normal }
            )
              .height(26)
              .padding({ left: Spacing.MD, right: Spacing.MD })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_on_primary'))
              .backgroundColor($r('sys.color.brand'))
              .borderRadius(Radius.SM)
              .enabled(!this.isAnyDownloading)
              .opacity(!this.isAnyDownloading ? 1.0 : 0.45)
              .onClick(() => {
                this.onDownload();
              })
          } else {
            Button(tr('重新下载/校验', 'Re-download / Verify', this.appLang), { type: ButtonType.Normal })
              .height(26)
              .padding({ left: Spacing.SM, right: Spacing.SM })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .borderRadius(Radius.SM)
              .enabled(!this.isAnyDownloading)
              .opacity(!this.isAnyDownloading ? 1.0 : 0.45)
              .onClick(() => {
                this.onDownload();
              })
          }
          if (this.hasArchive) {
            Button(
              `${tr('删安装包', 'Delete Package', this.appLang)} (${this.formatSizeTag(this.archiveMb)})`,
              { type: ButtonType.Normal }
            )
              .height(26)
              .padding({ left: Spacing.SM, right: Spacing.SM })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.font_secondary'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .borderRadius(Radius.SM)
              .enabled(!this.isAnyDownloading)
              .onClick(() => {
                this.onDeleteArchive();
              })
          }
          if (this.installed && this.canDeleteInstalled) {
            Button(
              `${tr('删除已解压', 'Delete Installed', this.appLang)} (${this.formatSizeTag(this.installedMb)})`,
              { type: ButtonType.Normal }
            )
              .height(26)
              .padding({ left: Spacing.SM, right: Spacing.SM })
              .fontSize(FontSize.MICRO)
              .fontColor($r('sys.color.warning'))
              .backgroundColor($r('sys.color.comp_background_tertiary'))
              .borderRadius(Radius.SM)
              .enabled(!this.isAnyDownloading)
              .onClick(() => {
                this.onDeleteInstalled();
              })
          }
        }
        .width('100%')
      }
    }
    .width('100%')
    .padding(Spacing.MD)
    .borderRadius(Radius.CARD)
    .backgroundColor(this.selected
      ? $r('sys.color.comp_emphasize_tertiary')
      : $r('sys.color.comp_background_primary'))
    .border({
      width: this.selected ? 1.5 : 0.6,
      color: this.selected ? $r('sys.color.brand') : $r('sys.color.comp_divider')
    })
    .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })
    .hoverEffect(HoverEffect.Highlight)
    .onClick(() => {
      this.onSelect();
    })
  }
}

@Component
export struct CreateInstanceSheet {
  filesDir: string = '';
  androidDir: string = '';
  compactLayout: boolean = false;
  onConfirm: (opts: CreateInstanceOptions) => void = (): void => {};
  onCancel: () => void = (): void => {};
  onToast: (msg: string) => void = (): void => {};
  onFirmwareChanged: () => void = (): void => {};

  @StorageProp('appLang') appLang: string = getAppLang();

  @State private containerWidthVp: number = 0;
  @State private deviceType: string = 'phone';
  @State private count: number = 1;
  @State private scenario: string = 'normal';
  @State private gpuMode: string = 'vulkan';
  @State private refreshRate: number = 120;
  @State private runMode: string = 'emulator';
  @State private diskLimitGb: number = 64;
  @State private namePrefix: string = '';

  // Image & GMS layer selection + download management
  // Default: Redroid 14 pure 64-bit without GMS (neither microG nor closed-source GMS)
  @State private baseImageId: string = 'redroid14';
  @State private gmsMode: string = 'none';
  @State private keepArchiveAfterExtract: boolean = true;
  @State private statusRedroid: ImageItemStatus = emptyImageStatus('redroid14', false);
  @State private statusRedroid3264: ImageItemStatus = emptyImageStatus('redroid14_3264', true);
  @State private statusAospPlay: ImageItemStatus = emptyImageStatus('aosp14_play', false);
  @State private statusGmsFull: ImageItemStatus = emptyImageStatus('gms_full', false);
  @State private statusMicrog: ImageItemStatus = emptyImageStatus('gms_microg', false);
  @State private probingImages: boolean = false;
  @State private activeDownloadId: string = '';
  @State private downloadPercent: number = 0;
  @State private downloadDetail: string = '';
  @State private downloadReceivedMb: number = 0;
  @State private downloadTotalMb: number = 0;
  @State private isPhoneHspMode: boolean = false;

  aboutToAppear(): void {
    this.isPhoneHspMode = isPhoneStandaloneOnlyMode(getHostCapability(this.filesDir));
    if (this.isPhoneHspMode) {
      this.baseImageId = 'redroid14';
    }
    this.refreshImageStatuses();
  }

  private handleConfirmCreate(): void {
    if (this.activeDownloadId.length > 0) return;
    const effectiveBaseId: string = this.isPhoneHspMode ? 'redroid14' : this.baseImageId;
    if (!this.isPhoneHspMode) {
      const selectedImg: ImageItemStatus = this.getStatusForItem(effectiveBaseId);
      if (!selectedImg.installed) {
        this.onToast(selectedImg.hasArchive
          ? tr('所选系统镜像尚未解压，请先点击卡片上的「解压本地安装包」', 'Selected image is not extracted yet. Tap "Extract Local Package" on the card first', this.appLang)
          : tr('所选系统镜像尚未下载，请先点击卡片上的「下载并安装」', 'Selected image is not downloaded yet. Tap "Download & Install" on the card first', this.appLang));
        return;
      }
    }
    if (this.gmsMode === 'full' && !this.statusGmsFull.installed) {
      this.onToast(tr('请先点击下方「下载并安装」或在 GMS 管理中本地导入完整 Google 服务包，或切换为不启用', 'Download Full GMS below, import locally in GMS Manager, or switch to None', this.appLang));
      return;
    }
    if (this.gmsMode === 'microg' && !this.statusMicrog.installed) {
      this.onToast(tr('请先点击下方「下载并安装」或在 GMS 管理中本地导入 microG 扩展包，或切换为不启用', 'Download microG below, import locally in GMS Manager, or switch to None', this.appLang));
      return;
    }
    this.onConfirm({
      deviceType: this.deviceType,
      androidVersion: 'Android 14',
      baseImageId: effectiveBaseId,
      gmsMode: this.gmsMode,
      count: this.count,
      scenario: this.scenario,
      compactDisk: false,
      namePrefix: this.namePrefix,
      gpuMode: this.gpuMode,
      refreshRate: this.refreshRate,
      runMode: this.runMode,
      diskLimitGb: this.diskLimitGb,
    });
  }

  private useTwoColScenarioGrid(): boolean {
    return this.compactLayout || (this.containerWidthVp > 0 && this.containerWidthVp < 720) || this.containerWidthVp === 0;
  }

  private async refreshImageStatuses(): Promise<void> {
    if (this.filesDir.length === 0) return;
    this.probingImages = true;
    try {
      const list: ImageItemStatus[] = await imageManager.probeAll(this.filesDir, this.androidDir);
      for (let i: number = 0; i < list.length; i++) {
        const item: ImageItemStatus = list[i];
        if (item.id === 'redroid14') this.statusRedroid = item;
        else if (item.id === 'redroid14_3264') this.statusRedroid3264 = item;
        else if (item.id === 'aosp14_play') this.statusAospPlay = item;
        else if (item.id === 'gms_full') this.statusGmsFull = item;
        else if (item.id === 'gms_microg') this.statusMicrog = item;
      }
    } catch (_e) {
    } finally {
      this.probingImages = false;
    }
  }

  private getStatusForItem(itemId: string): ImageItemStatus {
    if (itemId === 'redroid14') return this.statusRedroid;
    if (itemId === 'redroid14_3264') return this.statusRedroid3264;
    if (itemId === 'aosp14_play') return this.statusAospPlay;
    if (itemId === 'gms_full') return this.statusGmsFull;
    return this.statusMicrog;
  }

  private async startImageDownload(itemId: string): Promise<void> {
    if (this.filesDir.length === 0) return;
    if (this.activeDownloadId.length > 0) {
      this.onToast(tr('已有下载任务正在进行，请稍候或先取消', 'Another download is in progress. Please wait or cancel it first', this.appLang));
      return;
    }
    this.activeDownloadId = itemId;
    this.downloadPercent = 0;
    this.downloadReceivedMb = 0;
    this.downloadTotalMb = 0;
    this.downloadDetail = tr('准备开始...', 'Preparing...', this.appLang);

    const res: string = await imageManager.downloadAndInstall(
      itemId,
      this.filesDir,
      this.androidDir,
      this.keepArchiveAfterExtract,
      (p: ImageDownloadProgress) => {
        this.downloadPercent = p.percent;
        this.downloadReceivedMb = p.receivedMb;
        this.downloadTotalMb = p.totalMb;
        this.downloadDetail = p.detail;
      }
    );

    this.activeDownloadId = '';
    await this.refreshImageStatuses();
    this.onFirmwareChanged();

    if (res === 'OK') {
      if (itemId === 'redroid14' || itemId === 'redroid14_3264') {
        this.baseImageId = itemId;
      } else if (itemId === 'gms_full') {
        this.gmsMode = 'full';
      } else if (itemId === 'gms_microg') {
        this.gmsMode = 'microg';
      }
      this.onToast(this.downloadDetail.length > 0 ? this.downloadDetail : tr('下载与装配完成', 'Download and installation complete', this.appLang));
    } else if (res === 'CANCELLED') {
      this.onToast(tr('已取消下载', 'Download cancelled', this.appLang));
    } else {
      this.onToast(res.replace('ERR:', ''));
    }
  }

  private cancelImageDownload(): void {
    imageManager.cancelActiveDownload();
  }

  private async handleDeleteArchive(itemId: string): Promise<void> {
    if (this.activeDownloadId.length > 0) {
      this.onToast(tr('下载进行中，暂不可删除缓存', 'Cannot delete package while downloading', this.appLang));
      return;
    }
    const st: ImageItemStatus = this.getStatusForItem(itemId);
    const ok: boolean = await imageManager.deleteArchive(st);
    await this.refreshImageStatuses();
    this.onToast(ok
      ? tr('已删除原始安装包，释放存储空间', 'Package deleted to free up storage', this.appLang)
      : tr('删除安装包失败', 'Failed to delete package', this.appLang));
  }

  private async handleDeleteInstalled(itemId: string): Promise<void> {
    if (this.activeDownloadId.length > 0) {
      this.onToast(tr('下载进行中，暂不可删除镜像', 'Cannot delete image while downloading', this.appLang));
      return;
    }
    const st: ImageItemStatus = this.getStatusForItem(itemId);
    const ok: boolean = await imageManager.deleteInstalled(st, this.filesDir);
    await this.refreshImageStatuses();
    this.onFirmwareChanged();
    if (ok) {
      if ((itemId === 'aosp14_play' || itemId === 'redroid14_3264') && this.baseImageId === itemId) {
        this.baseImageId = 'redroid14';
      } else if (itemId === 'gms_full' && this.gmsMode === 'full') {
        this.gmsMode = 'none';
      } else if (itemId === 'gms_microg' && this.gmsMode === 'microg') {
        this.gmsMode = 'none';
      }
    }
    this.onToast(ok
      ? tr('已删除已解压镜像/组件', 'Installed image/component deleted', this.appLang)
      : tr('删除失败', 'Delete failed', this.appLang));
  }

  private animateSelection(fn: () => void): void {
    try {
      this.getUIContext().animateTo({
        duration: Motion.DUR_SHORT,
        curve: Motion.SPRING_SNAPPY
      }, fn);
    } catch (_e) {
      fn();
    }
  }

  @Builder
  private typeCard(key: string, title: string, desc: string, iconRes: Resource) {
    Row({ space: Spacing.MD }) {
      Stack({ alignContent: Alignment.Center }) {
        Column()
          .width(ControlSize.BTN_MD)
          .height(ControlSize.BTN_MD)
          .borderRadius(Radius.MD)
          .backgroundColor(
            this.deviceType === key
              ? $r('sys.color.comp_emphasize_secondary')
              : $r('sys.color.comp_background_tertiary')
          )
          .animation({ duration: Motion.DUR_MICRO, curve: Motion.STD_CURVE })
        SymbolGlyph(iconRes)
          .fontSize(IconSize.MD)
          .fontColor([
            this.deviceType === key
              ? $r('sys.color.icon_emphasize')
              : $r('sys.color.icon_secondary')
          ])
      }
      Column({ space: Spacing.XS }) {
        Text(title)
          .fontSize(FontSize.BODY_LG)
          .fontWeight(FontWeight.Medium)
          .fontColor(
            this.deviceType === key
              ? $r('sys.color.font_emphasize')
              : $r('sys.color.font_primary')
          )
        Text(desc)
          .fontSize(FontSize.MICRO)
          .fontColor($r('sys.color.font_secondary'))
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)
    }
    .layoutWeight(1)
    .padding(Spacing.MD)
    .borderRadius(Radius.CARD)
    .backgroundColor(
      this.deviceType === key
        ? $r('sys.color.comp_emphasize_tertiary')
        : $r('sys.color.comp_background_primary')
    )
    .border({
      width: this.deviceType === key ? 1.5 : 0.6,
      color: this.deviceType === key ? $r('sys.color.brand') : $r('sys.color.comp_divider')
    })
    .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.97 })
    .onClick(() => {
      this.animateSelection(() => {
        this.deviceType = key;
      });
    })
  }

  @Builder
  private scenarioCard(key: string, title: string, spec: string, desc: string) {
    Column({ space: Spacing.XS }) {
      Row() {
        Text(title)
          .fontSize(FontSize.BODY_MD)
          .fontWeight(FontWeight.Medium)
          .fontColor(
            this.scenario === key
              ? $r('sys.color.font_emphasize')
              : $r('sys.color.font_primary')
          )
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Blank()
        if (this.scenario === key) {
          SymbolGlyph($r('sys.symbol.checkmark'))
            .fontSize(IconSize.XS)
            .fontColor([$r('sys.color.icon_emphasize')])
            .transition(Motion.pillPopTransition())
        }
      }
      .width('100%')

      Text(spec)
        .fontSize(FontSize.MICRO)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_secondary'))
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Text(desc)
        .fontSize(FontSize.MICRO)
        .fontColor($r('sys.color.font_tertiary'))
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .layoutWeight(1)
    .constraintSize({ minHeight: 84 })
    .padding(Spacing.MD)
    .alignItems(HorizontalAlign.Start)
    .borderRadius(Radius.CARD)
    .backgroundColor(
      this.scenario === key
        ? $r('sys.color.comp_emphasize_tertiary')
        : $r('sys.color.comp_background_primary')
    )
    .border({
      width: this.scenario === key ? 1.5 : 0.6,
      color: this.scenario === key ? $r('sys.color.brand') : $r('sys.color.comp_divider')
    })
    .animation({ duration: Motion.DUR_SHORT, curve: Motion.SPRING_SNAPPY })
    .hoverEffect(HoverEffect.Highlight)
    .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.97 })
    .onClick(() => {
      this.animateSelection(() => {
        this.scenario = key;
      });
    })
  }

  @Builder
  private countStepper() {
    Row({ space: Spacing.SM }) {
      Button({ type: ButtonType.Normal }) {
        SymbolGlyph($r('sys.symbol.minus'))
          .fontSize(IconSize.SM)
          .fontColor([this.count > 1 ? $r('sys.color.icon_primary') : $r('sys.color.icon_fourth')])
      }
      .width(ControlSize.BTN_SM)
      .height(ControlSize.BTN_SM)
      .padding(0)
      .borderRadius(Radius.SM)
      .backgroundColor($r('sys.color.comp_background_tertiary'))
      .enabled(this.count > 1)
      .hoverEffect(HoverEffect.Highlight)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
      .onClick(() => {
        if (this.count > 1) this.count -= 1;
      })

      Text(`${this.count}`)
        .fontSize(FontSize.BODY_LG)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.font_primary'))
        .width(24)
        .textAlign(TextAlign.Center)

      Button({ type: ButtonType.Normal }) {
        SymbolGlyph($r('sys.symbol.plus'))
          .fontSize(IconSize.SM)
          .fontColor([this.count < 5 ? $r('sys.color.icon_primary') : $r('sys.color.icon_fourth')])
      }
      .width(ControlSize.BTN_SM)
      .height(ControlSize.BTN_SM)
      .padding(0)
      .borderRadius(Radius.SM)
      .backgroundColor($r('sys.color.comp_background_tertiary'))
      .enabled(this.count < 5)
      .hoverEffect(HoverEffect.Highlight)
      .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.92 })
      .onClick(() => {
        if (this.count < 5) this.count += 1;
      })
    }
    .height(ControlSize.INPUT_H)
    .alignItems(VerticalAlign.Center)
  }

  build() {
    Column({ space: 0 }) {
      // Custom Top Header Bar with Cancel / Create Now buttons (matches DeviceSettingsSheet; no bottom bar)
      Row({ space: Spacing.SM }) {
        Column({ space: 2 }) {
          Text(this.compactLayout
            ? tr('新建设备', 'New Device', this.appLang)
            : tr('新建 Android 设备', 'New Android Device', this.appLang))
            .fontSize(this.compactLayout ? FontSize.TITLE_MD : FontSize.TITLE_LG)
            .fontWeight(FontWeight.Bold)
            .fontColor($r('sys.color.font_primary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(tr(
            `将创建 ${this.count} 台独立存储设备`,
            this.count === 1 ? '1 isolated Android 14 device' : `${this.count} isolated Android 14 devices`,
            this.appLang
          ))
            .fontSize(FontSize.MICRO)
            .fontColor($r('sys.color.font_tertiary'))
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .alignItems(HorizontalAlign.Start)
        .layoutWeight(1)

        Row({ space: Spacing.SM }) {
          Button(tr('取消', 'Cancel', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.MD, right: Spacing.MD })
            .fontSize(FontSize.CAPTION)
            .fontColor($r('sys.color.font_secondary'))
            .backgroundColor($r('sys.color.comp_background_tertiary'))
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(() => {
              if (this.activeDownloadId.length > 0) {
                this.cancelImageDownload();
              }
              this.onCancel();
            })

          Button(tr('立即创建', 'Create Now', this.appLang), { type: ButtonType.Capsule })
            .height(ControlSize.BTN_SM)
            .padding({ left: Spacing.LG, right: Spacing.LG })
            .fontSize(FontSize.CAPTION)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.font_on_primary'))
            .backgroundColor($r('sys.color.brand'))
            .enabled(this.activeDownloadId.length === 0)
            .opacity(this.activeDownloadId.length === 0 ? 1.0 : 0.45)
            .hoverEffect(HoverEffect.Highlight)
            .clickEffect({ level: ClickEffectLevel.LIGHT, scale: 0.95 })
            .onClick(() => {
              this.handleConfirmCreate();
            })
        }
        .alignItems(VerticalAlign.Center)
        .flexShrink(0)
      }
      .width('100%')
      .padding({
        left: this.compactLayout ? Spacing.LG : Spacing.XXL,
        right: this.compactLayout ? Spacing.LG : Spacing.XXL,
        top: Spacing.LG,
        bottom: Spacing.MD
      })
      .alignItems(VerticalAlign.Center)

      Divider().color($r('sys.color.comp_divider')).opacity(0.35)

      Scroll() {
        Column({ space: Spacing.LG }) {
          // 1. Device Type
          Column({ space: Spacing.SM }) {
            Text(tr('设备形态', 'Form Factor', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))
            Row({ space: Spacing.MD }) {
              this.typeCard(
                'phone',
                tr('手机', 'Phone', this.appLang),
                tr('720×1280 竖屏', '720×1280 Portrait', this.appLang),
                $r('sys.symbol.phone_1')
              )
              this.typeCard(
                'tablet',
                tr('平板', 'Tablet', this.appLang),
                tr('1600×900 横屏', '1600×900 Landscape', this.appLang),
                $r('sys.symbol.pad_fill')
              )
            }
            .width('100%')
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)

          // 2. Count & Name
          Row({ space: Spacing.LG }) {
            Column({ space: Spacing.SM }) {
              Text(tr('创建数量', 'Quantity', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))
              this.countStepper()
            }
            .alignItems(HorizontalAlign.Start)

            Column({ space: Spacing.SM }) {
              Text(tr('设备名称（可选）', 'Device Name (Optional)', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))
              TextInput({
                placeholder: tr('例如：工作环境 / 测试机', 'e.g. Work / Test Device', this.appLang),
                text: this.namePrefix
              })
                .height(ControlSize.INPUT_H)
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_primary'))
                .placeholderColor($r('sys.color.font_tertiary'))
                .backgroundColor($r('sys.color.comp_background_primary'))
                .borderRadius(Radius.MD)
                .border({ width: 0.6, color: $r('sys.color.comp_divider') })
                .maxLength(32)
                .onChange((val: string) => {
                  this.namePrefix = val;
                })
            }
            .layoutWeight(1)
            .alignItems(HorizontalAlign.Start)
          }
          .width('100%')

          // 3. System Image & Google Services (Phone Mode: locked to built-in 64-bit HSP; PC/Tablet: 64-bit + 32/64-bit)
          Column({ space: Spacing.SM }) {
            if (this.isPhoneHspMode) {
              Text(tr('系统运行环境', 'System Runtime', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_secondary'))

              Row({ space: Spacing.SM }) {
                SymbolGlyph($r('sys.symbol.checkmark_circle_fill'))
                  .fontSize(IconSize.MD)
                  .fontColor(['#19A957'])
                Column({ space: 2 }) {
                  Row({ space: Spacing.XS }) {
                    Text(tr('Android 14 内置系统', 'Built-in Android 14', this.appLang))
                      .fontSize(FontSize.BODY_MD)
                      .fontWeight(FontWeight.Medium)
                      .fontColor($r('sys.color.font_primary'))
                    Text(tr('64 位', '64-bit', this.appLang))
                      .fontSize(FontSize.MICRO)
                      .fontColor($r('sys.color.font_secondary'))
                      .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                      .borderRadius(Radius.BADGE)
                      .backgroundColor($r('sys.color.comp_background_tertiary'))
                    Text(tr('已就绪', 'Ready', this.appLang))
                      .fontSize(FontSize.MICRO)
                      .fontColor('#19A957')
                      .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                      .borderRadius(Radius.BADGE)
                      .backgroundColor('#1A19A957')
                  }
                  Text(tr(
                    '手机版已内置签名 64 位 Android 14 系统，无需额外下载固件（仅支持 64 位应用）',
                    'Pre-signed 64-bit Android 14 core is built in — no firmware download needed (64-bit apps only)',
                    this.appLang
                  ))
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_tertiary'))
                    .lineHeight(16)
                }
                .alignItems(HorizontalAlign.Start)
                .layoutWeight(1)
              }
              .width('100%')
              .padding(Spacing.MD)
              .borderRadius(Radius.CARD)
              .backgroundColor($r('sys.color.comp_background_primary'))
              .border({ width: 0.6, color: $r('sys.color.comp_divider') })
              .alignItems(VerticalAlign.Center)
            } else {
              Row({ space: Spacing.SM }) {
                Text(tr('系统镜像与 Google 组件（按需下载 · 可保留或删除）', 'System Image & Google Services (On-demand)', this.appLang))
                  .fontSize(FontSize.BODY_MD)
                  .fontWeight(FontWeight.Medium)
                  .fontColor($r('sys.color.font_secondary'))
                  .layoutWeight(1)
                Row({ space: Spacing.XS }) {
                  Text(tr('保留安装包', 'Keep Package', this.appLang))
                    .fontSize(FontSize.MICRO)
                    .fontColor($r('sys.color.font_secondary'))
                  Toggle({ type: ToggleType.Switch, isOn: this.keepArchiveAfterExtract })
                    .selectedColor($r('sys.color.brand'))
                    .width(36)
                    .height(20)
                    .onChange((isOn: boolean) => {
                      this.keepArchiveAfterExtract = isOn;
                    })
                }
                .alignItems(VerticalAlign.Center)
              }
              .width('100%')
              .alignItems(VerticalAlign.Center)

              ImageDownloadCard({
                title: tr('Android 14 标准版（默认推荐）', 'Android 14 Standard (Recommended)', this.appLang),
                desc: tr('纯净轻量 64 位系统，原生硬件图形加速，内存占用更低、启动更快', 'Clean lightweight 64-bit system with native hardware graphics acceleration, lower memory footprint and faster boot', this.appLang),
                archTag: tr('64 位', '64-bit', this.appLang),
                supports32Bit: false,
                gmsTag: tr('纯净版', 'Clean', this.appLang),
                estSizeLabel: tr('约 643 MB', '~643 MB', this.appLang),
                selected: this.baseImageId === 'redroid14',
                installed: this.statusRedroid.installed,
                canDeleteInstalled: this.statusRedroid.canDeleteInstalled,
                installedMb: this.statusRedroid.installedMb,
                hasArchive: this.statusRedroid.hasArchive,
                archiveMb: this.statusRedroid.archiveMb,
                isDownloading: this.activeDownloadId === 'redroid14',
                isAnyDownloading: this.activeDownloadId.length > 0,
                downloadPercent: this.downloadPercent,
                downloadDetail: this.downloadDetail,
                downloadReceivedMb: this.downloadReceivedMb,
                downloadTotalMb: this.downloadTotalMb,
                onSelect: () => { this.animateSelection(() => { this.baseImageId = 'redroid14'; }); },
                onDownload: () => { this.startImageDownload('redroid14'); },
                onCancel: () => { this.cancelImageDownload(); },
                onDeleteArchive: () => { this.handleDeleteArchive('redroid14'); },
                onDeleteInstalled: () => { this.handleDeleteInstalled('redroid14'); },
              })

              ImageDownloadCard({
                title: tr('Android 14 兼容版（支持 32/64 位应用）', 'Android 14 Compat (32/64-bit Apps)', this.appLang),
                desc: tr('完整兼容 32 位与 64 位应用及游戏，支持配合加速引擎提升老游戏运行流畅度', 'Full compatibility for 32-bit and 64-bit apps and games, with accelerator support for smoother legacy game performance', this.appLang),
                archTag: tr('32/64 位', '32/64-bit', this.appLang),
                supports32Bit: true,
                gmsTag: tr('全兼容', 'Full Compat', this.appLang),
                estSizeLabel: tr('约 763 MB', '~763 MB', this.appLang),
                selected: this.baseImageId === 'redroid14_3264',
                installed: this.statusRedroid3264.installed,
                canDeleteInstalled: this.statusRedroid3264.canDeleteInstalled,
                installedMb: this.statusRedroid3264.installedMb,
                hasArchive: this.statusRedroid3264.hasArchive,
                archiveMb: this.statusRedroid3264.archiveMb,
                isDownloading: this.activeDownloadId === 'redroid14_3264',
                isAnyDownloading: this.activeDownloadId.length > 0,
                downloadPercent: this.downloadPercent,
                downloadDetail: this.downloadDetail,
                downloadReceivedMb: this.downloadReceivedMb,
                downloadTotalMb: this.downloadTotalMb,
                onSelect: () => { this.animateSelection(() => { this.baseImageId = 'redroid14_3264'; }); },
                onDownload: () => { this.startImageDownload('redroid14_3264'); },
                onCancel: () => { this.cancelImageDownload(); },
                onDeleteArchive: () => { this.handleDeleteArchive('redroid14_3264'); },
                onDeleteInstalled: () => { this.handleDeleteInstalled('redroid14_3264'); },
              })
            }

            Text(tr('Google 服务扩展包（默认关闭 · 可按需启用）', 'Google Services Add-on (Off by Default)', this.appLang))
              .fontSize(FontSize.CAPTION)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))
              .padding({ top: Spacing.XS })

            Flex({
              wrap: FlexWrap.Wrap,
              space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
            }) {
              CreateSegmentChip({
                label: tr('不启用（默认纯净）', 'None (Clean)', this.appLang),
                active: this.gmsMode === 'none',
                onTap: () => { this.animateSelection(() => { this.gmsMode = 'none'; }); }
              })
              CreateSegmentChip({
                label: this.statusMicrog.installed
                  ? tr('轻量 microG ✓', 'Lightweight microG ✓', this.appLang)
                  : tr('轻量 microG', 'Lightweight microG', this.appLang),
                active: this.gmsMode === 'microg',
                onTap: () => { this.animateSelection(() => { this.gmsMode = 'microg'; }); }
              })
              CreateSegmentChip({
                label: this.statusGmsFull.installed
                  ? tr('完整 GMS ✓', 'Full GMS ✓', this.appLang)
                  : tr('完整 GMS', 'Full GMS', this.appLang),
                active: this.gmsMode === 'full',
                onTap: () => { this.animateSelection(() => { this.gmsMode = 'full'; }); }
              })
            }
            .width('100%')

            if (this.gmsMode === 'microg') {
              ImageDownloadCard({
                title: tr('轻量开源 microG（轻量兼容 Google 基础服务）', 'Lightweight microG (Lightweight Google services compatibility)', this.appLang),
                desc: tr('免 Google 官方设备认证，低内存占用；适合基础推送与开源替代场景', 'No Google device registration needed, low memory footprint; ideal for basic push notifications and open-source compatibility', this.appLang),
                archTag: tr('扩展层', 'Add-on', this.appLang),
                supports32Bit: false,
                gmsTag: tr('开源', 'Open Source', this.appLang),
                estSizeLabel: tr('约 108 MB', '~108 MB', this.appLang),
                selected: true,
                installed: this.statusMicrog.installed,
                canDeleteInstalled: this.statusMicrog.canDeleteInstalled,
                installedMb: this.statusMicrog.installedMb,
                hasArchive: this.statusMicrog.hasArchive,
                archiveMb: this.statusMicrog.archiveMb,
                isDownloading: this.activeDownloadId === 'gms_microg',
                isAnyDownloading: this.activeDownloadId.length > 0,
                downloadPercent: this.downloadPercent,
                downloadDetail: this.downloadDetail,
                downloadReceivedMb: this.downloadReceivedMb,
                downloadTotalMb: this.downloadTotalMb,
                onSelect: () => { this.gmsMode = 'microg'; },
                onDownload: () => { this.startImageDownload('gms_microg'); },
                onCancel: () => { this.cancelImageDownload(); },
                onDeleteArchive: () => { this.handleDeleteArchive('gms_microg'); },
                onDeleteInstalled: () => { this.handleDeleteInstalled('gms_microg'); },
              })
            } else if (this.gmsMode === 'full') {
              ImageDownloadCard({
                title: tr('完整 Google Play 与服务框架', 'Full Google Play & services', this.appLang),
                desc: tr('完整 Play 服务与 Play 商店；首次使用支持内置一键官方认证向导及认证 ID 备份/导入', 'Complete Google Play Services & Play Store with built-in device registration wizard and ID backup/restore', this.appLang),
                archTag: tr('扩展层', 'Add-on', this.appLang),
                supports32Bit: false,
                gmsTag: tr('官方服务', 'Official', this.appLang),
                estSizeLabel: tr('约 412 MB', '~412 MB', this.appLang),
                selected: true,
                installed: this.statusGmsFull.installed,
                canDeleteInstalled: this.statusGmsFull.canDeleteInstalled,
                installedMb: this.statusGmsFull.installedMb,
                hasArchive: this.statusGmsFull.hasArchive,
                archiveMb: this.statusGmsFull.archiveMb,
                isDownloading: this.activeDownloadId === 'gms_full',
                isAnyDownloading: this.activeDownloadId.length > 0,
                downloadPercent: this.downloadPercent,
                downloadDetail: this.downloadDetail,
                downloadReceivedMb: this.downloadReceivedMb,
                downloadTotalMb: this.downloadTotalMb,
                onSelect: () => { this.gmsMode = 'full'; },
                onDownload: () => { this.startImageDownload('gms_full'); },
                onCancel: () => { this.cancelImageDownload(); },
                onDeleteArchive: () => { this.handleDeleteArchive('gms_full'); },
                onDeleteInstalled: () => { this.handleDeleteInstalled('gms_full'); },
              })
            }
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)

          // 4. Scenario Presets
          Column({ space: Spacing.SM }) {
            Text(tr('性能场景', 'Performance Preset', this.appLang))
              .fontSize(FontSize.BODY_MD)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.font_secondary'))
            if (this.useTwoColScenarioGrid()) {
              Column({ space: Spacing.SM }) {
                Row({ space: Spacing.SM }) {
                  this.scenarioCard(
                    'multiopen',
                    tr('多开游戏', 'Multi-Game', this.appLang),
                    tr('2 核 · 2 GB · 30Hz', '2 Cores · 2 GB · 30Hz', this.appLang),
                    tr('适合同时多开手游', 'Ideal for multiple mobile games', this.appLang)
                  )
                  this.scenarioCard(
                    'extreme',
                    tr('极致挂机', 'Ultra Eco', this.appLang),
                    tr('1 核 · 1.5 GB · 30Hz', '1 Core · 1.5 GB · 30Hz', this.appLang),
                    tr('最低占用批量挂机', 'Minimal footprint for AFK tasks', this.appLang)
                  )
                }
                .width('100%')
                .alignItems(VerticalAlign.Top)

                Row({ space: Spacing.SM }) {
                  this.scenarioCard(
                    'normal',
                    tr('均衡常规', 'Balanced', this.appLang),
                    tr('4 核 · 4 GB', '4 Cores · 4 GB', this.appLang),
                    tr('日常应用均衡流畅', 'Smooth everyday app performance', this.appLang)
                  )
                  this.scenarioCard(
                    'performance',
                    tr('性能满血', 'High Perf', this.appLang),
                    tr('8 核 · 6 GB', '8 Cores · 6 GB', this.appLang),
                    tr('高帧率单开体验', 'High-FPS single-device experience', this.appLang)
                  )
                }
                .width('100%')
                .alignItems(VerticalAlign.Top)
              }
              .width('100%')
            } else {
              Row({ space: Spacing.MD }) {
                this.scenarioCard(
                  'multiopen',
                  tr('多开游戏', 'Multi-Game', this.appLang),
                  tr('2 核 · 2 GB · 30Hz', '2 Cores · 2 GB · 30Hz', this.appLang),
                  tr('适合同时多开手游', 'Ideal for multiple mobile games', this.appLang)
                )
                this.scenarioCard(
                  'extreme',
                  tr('极致挂机', 'Ultra Eco', this.appLang),
                  tr('1 核 · 1.5 GB · 30Hz', '1 Core · 1.5 GB · 30Hz', this.appLang),
                  tr('最低占用批量挂机', 'Minimal footprint for AFK tasks', this.appLang)
                )
                this.scenarioCard(
                  'normal',
                  tr('均衡常规', 'Balanced', this.appLang),
                  tr('4 核 · 4 GB', '4 Cores · 4 GB', this.appLang),
                  tr('日常应用均衡流畅', 'Smooth everyday app performance', this.appLang)
                )
                this.scenarioCard(
                  'performance',
                  tr('性能满血', 'High Perf', this.appLang),
                  tr('8 核 · 6 GB', '8 Cores · 6 GB', this.appLang),
                  tr('高帧率单开体验', 'High-FPS single-device experience', this.appLang)
                )
              }
              .width('100%')
              .alignItems(VerticalAlign.Top)
            }
          }
          .width('100%')
          .alignItems(HorizontalAlign.Start)

          // 5. Graphics Engine, Refresh Rate, Launch Mode & Disk Size
          Column({ space: Spacing.MD }) {
            Row({ space: Spacing.MD }) {
              Text(tr('渲染引擎', 'Renderer', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_secondary'))
                .width(this.appLang === 'en' ? 88 : 64)
              Flex({
                wrap: FlexWrap.Wrap,
                space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
              }) {
                CreateSegmentChip({
                  label: tr('Vulkan 加速', 'Vulkan', this.appLang),
                  active: this.gpuMode === 'vulkan',
                  onTap: () => { this.animateSelection(() => { this.gpuMode = 'vulkan'; }); }
                })
                CreateSegmentChip({
                  label: 'OpenGL ES',
                  active: this.gpuMode === 'gles',
                  onTap: () => { this.animateSelection(() => { this.gpuMode = 'gles'; }); }
                })
                CreateSegmentChip({
                  label: tr('CPU 软件渲染', 'CPU Software', this.appLang),
                  active: this.gpuMode === 'swiftshader',
                  onTap: () => { this.animateSelection(() => { this.gpuMode = 'swiftshader'; }); }
                })
              }
              .layoutWeight(1)
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)

            Row({ space: Spacing.MD }) {
              Text(tr('屏幕帧率', 'Refresh Rate', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_secondary'))
                .width(this.appLang === 'en' ? 88 : 64)
              Flex({
                wrap: FlexWrap.Wrap,
                space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
              }) {
                CreateSegmentChip({
                  label: '60 Hz',
                  active: this.refreshRate === 60,
                  onTap: () => { this.animateSelection(() => { this.refreshRate = 60; }); }
                })
                CreateSegmentChip({
                  label: '90 Hz',
                  active: this.refreshRate === 90,
                  onTap: () => { this.animateSelection(() => { this.refreshRate = 90; }); }
                })
                CreateSegmentChip({
                  label: '120 Hz',
                  active: this.refreshRate === 120,
                  onTap: () => { this.animateSelection(() => { this.refreshRate = 120; }); }
                })
              }
              .layoutWeight(1)
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)

            Row({ space: Spacing.MD }) {
              Text(tr('运行模式', 'Run Mode', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_secondary'))
                .width(this.appLang === 'en' ? 88 : 64)
              Text(supportsFreeformAppWindow()
                ? tr(
                    '默认以「传统模拟器（独立窗口）」创建，如需切换为「应用融合（自由窗口）」（全局限 1 台）请在应用设置中绑定',
                    'Created in Classic Emulator (Standalone) mode by default. Assign App Fusion (max 1 device) in App Settings.',
                    this.appLang
                  )
                : tr(
                    '手机模式当前固定以「传统模拟器（独立窗口）」运行，自由窗口与融合模式将在后续版本开放',
                    'Phone Mode runs in Traditional Emulator (Standalone Window) mode only; Freeform window mode is coming soon.',
                    this.appLang
                  ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
                .layoutWeight(1)
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)

            Row({ space: Spacing.MD }) {
              Text(tr('存储空间', 'Storage', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontColor($r('sys.color.font_secondary'))
                .width(this.appLang === 'en' ? 88 : 64)
              Flex({
                wrap: FlexWrap.Wrap,
                space: { main: { value: Spacing.SM, unit: LengthUnit.VP }, cross: { value: Spacing.SM, unit: LengthUnit.VP } }
              }) {
                ForEach(DISK_SIZE_OPTIONS_GB, (gb: number) => {
                  CreateSegmentChip({
                    label: `${gb} GB`,
                    active: this.diskLimitGb === gb,
                    onTap: () => { this.animateSelection(() => { this.diskLimitGb = gb; }); }
                  })
                }, (gb: number) => `create_disk_${gb}`)
              }
              .layoutWeight(1)
            }
            .width('100%')
            .alignItems(VerticalAlign.Center)
          }
          .width('100%')
          .padding(Spacing.LG)
          .borderRadius(Radius.CARD)
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: 0.6, color: $r('sys.color.comp_divider') })

          // 6. Isolated Data Storage Note
          Row({ space: Spacing.MD }) {
            SymbolGlyph($r('sys.symbol.externaldrive'))
              .fontSize(IconSize.MD)
              .fontColor([$r('sys.color.icon_emphasize')])
            Column({ space: Spacing.XS }) {
              Text(tr('独立隔离数据分区', 'Isolated Data Storage', this.appLang))
                .fontSize(FontSize.BODY_MD)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.font_primary'))
              Text(tr(
                '每台设备均拥有独立的应用数据与存储目录，互不干扰',
                'Each device has its own isolated app data and storage directories',
                this.appLang
              ))
                .fontSize(FontSize.MICRO)
                .fontColor($r('sys.color.font_tertiary'))
            }
            .alignItems(HorizontalAlign.Start)
            .layoutWeight(1)
          }
          .width('100%')
          .padding({ left: Spacing.LG, right: Spacing.LG, top: Spacing.MD, bottom: Spacing.MD })
          .borderRadius(Radius.CARD)
          .backgroundColor($r('sys.color.comp_background_primary'))
          .border({ width: 0.6, color: $r('sys.color.comp_divider') })
          .alignItems(VerticalAlign.Center)
        }
        .width('100%')
        .padding({
          left: this.compactLayout ? Spacing.LG : Spacing.XXL,
          right: this.compactLayout ? Spacing.LG : Spacing.XXL,
          top: Spacing.MD,
          bottom: Spacing.XXL
        })
      }
      .width('100%')
      .layoutWeight(1)
      .clip(true)
      .align(Alignment.TopStart)
      .scrollBar(BarState.Auto)
      .scrollBarWidth(3)
      .scrollBarColor($r('sys.color.comp_divider'))
    }
    .width('100%')
    .height('100%')
    .onAreaChange((_oldVal: Area, newVal: Area) => {
      const w: number = Number(newVal.width);
      if (w > 0) {
        this.containerWidthVp = w;
      }
    })
  }
}
