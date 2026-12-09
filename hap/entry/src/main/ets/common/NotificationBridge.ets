import { common, wantAgent } from '@kit.AbilityKit';
import { notificationManager } from '@kit.NotificationKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { tr } from './I18n';
import { getAppBundleName } from './UserDirHelper';

const TAG: string = 'SvboxNotifBridge';

class NotificationBridgeService {
  private permRequested: boolean = false;
  private enabled: boolean = true;
  private keyToId: Map<string, number> = new Map<string, number>();
  private nextId: number = 20001;

  setEnabled(en: boolean): void {
    this.enabled = en;
  }

  async ensurePermission(ctx: common.UIAbilityContext | undefined): Promise<void> {
    if (!ctx || this.permRequested) return;
    this.permRequested = true;
    try {
      const allowed: boolean = await notificationManager.isNotificationEnabled();
      if (!allowed) {
        await notificationManager.requestEnableNotification(ctx);
      }
    } catch (err) {
      hilog.warn(0x0000, TAG, 'requestEnableNotification warn: %{public}s', String(err));
    }
  }

  private allocId(key: string): number {
    const existing: number | undefined = this.keyToId.get(key);
    if (existing !== undefined) return existing;
    const id: number = this.nextId++;
    if (this.nextId > 99000) this.nextId = 20001;
    this.keyToId.set(key, id);
    return id;
  }

  async onAndroidNotificationPosted(
    fusionInstanceId: string,
    key: string,
    pkg: string,
    appName: string,
    title: string,
    text: string
  ): Promise<void> {
    if (!this.enabled || pkg.length === 0) return;
    try {
      const nid: number = this.allocId(key.length > 0 ? key : `${pkg}_${Date.now()}`);
      const wantInfo: wantAgent.WantAgentInfo = {
        wants: [{
          bundleName: getAppBundleName(),
          abilityName: 'AppWindowAbility',
          parameters: {
            'instanceId': fusionInstanceId.length > 0 ? fusionInstanceId : 'inst_0',
            'androidPkg': pkg,
            'androidComp': '',
            'androidLabel': appName.length > 0 ? appName : pkg,
            'moveTaskId': '-1',
          },
        }],
        actionType: wantAgent.OperationType.START_ABILITY,
        requestCode: nid,
        actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG],
      };
      const agent = await wantAgent.getWantAgent(wantInfo);
      const displayTitle: string = appName.length > 0
        ? (title.length > 0 && title !== appName ? `${appName} · ${title}` : appName)
        : (title.length > 0 ? title : pkg);
      const displayText: string = text.length > 0
        ? text
        : (title.length > 0 ? title : tr('收到一条新消息', 'New notification'));
      const req: notificationManager.NotificationRequest = {
        id: nid,
        content: {
          notificationContentType: notificationManager.ContentType.NOTIFICATION_CONTENT_BASIC_TEXT,
          normal: {
            title: displayTitle,
            text: displayText,
            additionalText: tr('SVBox 模拟器', 'SVBox Emulator'),
          },
        },
        wantAgent: agent,
        tapDismissed: true,
      };
      await notificationManager.publish(req);
      hilog.info(0x0000, TAG, 'Bridged Android notification pkg=%{public}s id=%{public}d', pkg, nid);
    } catch (err) {
      hilog.warn(0x0000, TAG, 'publish notification warn: %{public}s', String(err));
    }
  }

  async onAndroidNotificationRemoved(key: string): Promise<void> {
    const id: number | undefined = this.keyToId.get(key);
    if (id === undefined) return;
    this.keyToId.delete(key);
    try {
      await notificationManager.cancel(id);
    } catch (_e) {
    }
  }

  async clearAll(): Promise<void> {
    const ids: number[] = Array.from(this.keyToId.values());
    this.keyToId.clear();
    for (let i: number = 0; i < ids.length; i++) {
      try {
        await notificationManager.cancel(ids[i]);
      } catch (_e) {
      }
    }
  }
}

export const notificationBridge: NotificationBridgeService = new NotificationBridgeService();
