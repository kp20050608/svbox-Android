import { common, wantAgent } from '@kit.AbilityKit';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { isPcDevice } from './DeviceProfile';
import { getAppBundleName } from './UserDirHelper';

const TAG: string = 'SvboxBgKeepAlive';

class BackgroundKeepAliveService {
  private active: boolean = false;
  private busy: boolean = false;

  async syncKeepAlive(ctx: common.UIAbilityContext | undefined, runningCount: number): Promise<void> {
    if (!ctx || this.busy) return;
    if (runningCount > 0 && !this.active) {
      this.busy = true;
      try {
        const wantInfo: wantAgent.WantAgentInfo = {
          wants: [{
            bundleName: getAppBundleName(),
            abilityName: 'EntryAbility',
          }],
          actionType: wantAgent.OperationType.START_ABILITY,
          requestCode: 1001,
          actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG],
        };
        const agent = await wantAgent.getWantAgent(wantInfo);
        const mode: backgroundTaskManager.BackgroundMode = isPcDevice()
          ? backgroundTaskManager.BackgroundMode.TASK_KEEPING
          : backgroundTaskManager.BackgroundMode.AUDIO_PLAYBACK;
        await backgroundTaskManager.startBackgroundRunning(ctx, mode, agent);
        this.active = true;
        hilog.info(0x0000, TAG, 'startBackgroundRunning OK (mode=%{public}d, running=%{public}d)',
          mode, runningCount);
      } catch (err) {
        hilog.warn(0x0000, TAG, 'startBackgroundRunning skipped: %{public}s', String(err));
      } finally {
        this.busy = false;
      }
    } else if (runningCount === 0 && this.active) {
      this.busy = true;
      try {
        await backgroundTaskManager.stopBackgroundRunning(ctx);
        this.active = false;
        hilog.info(0x0000, TAG, 'stopBackgroundRunning OK');
      } catch (err) {
        hilog.warn(0x0000, TAG, 'stopBackgroundRunning warn: %{public}s', String(err));
      } finally {
        this.busy = false;
      }
    }
  }

  isActive(): boolean {
    return this.active;
  }
}

export const backgroundKeepAlive: BackgroundKeepAliveService = new BackgroundKeepAliveService();
