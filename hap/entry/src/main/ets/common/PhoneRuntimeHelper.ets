import { common } from '@kit.AbilityKit';
import { moduleInstallManager } from '@kit.StoreKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { getAppLang, tr } from './I18n';

const TAG: string = 'SvboxPhoneRuntime';
export const PHONE_RUNTIME_HSP_MODULE: string = 'android14_core';

export interface PhoneRuntimeStatus {
  installed: boolean;
  detail: string;
}

export interface PhoneRuntimeDownloadProgress {
  percent: number;
  downloadedMb: number;
  totalMb: number;
  statusText: string;
}

/**
 * Checks whether the on-demand `android14_core` HSP signed runtime module is installed.
 */
export function checkPhoneRuntimeInstalled(): PhoneRuntimeStatus {
  const lang: string = getAppLang();
  try {
    const info: moduleInstallManager.InstalledModule =
      moduleInstallManager.getInstalledModule(PHONE_RUNTIME_HSP_MODULE);
    if (info && info.installStatus === moduleInstallManager.InstallStatus.INSTALLED) {
      return {
        installed: true,
        detail: tr('Android 14 原生签名运行库已安装就绪', 'Android 14 native runtime module is ready', lang),
      };
    }
    return {
      installed: false,
      detail: tr('需要按需下载 Android 14 运行库组件（约 260 MB，建议 Wi-Fi）', 'Android 14 runtime module (~260 MB) required via AppGallery on-demand download', lang),
    };
  } catch (err) {
    // On sideloaded local builds where android14_core is already installed alongside entry,
    // moduleInstallManager may throw if AppGallery service is unavailable; C++ Tier 1S probe
    // remains the authoritative fallback.
    hilog.warn(0x0000, TAG, 'getInstalledModule(android14_core) note: %{public}s', String(err));
    return {
      installed: true,
      detail: tr('本地已加载 Android 14 运行库', 'Local Android 14 runtime available', lang),
    };
  }
}

/**
 * Triggers AppGallery on-demand download of the `android14_core` HSP module via moduleInstallManager.
 */
export async function fetchPhoneRuntimeModule(
  ctx: common.UIAbilityContext,
  onProgress: (p: PhoneRuntimeDownloadProgress) => void
): Promise<string> {
  const lang: string = getAppLang();
  try {
    const provider: moduleInstallManager.ModuleInstallProvider =
      new moduleInstallManager.ModuleInstallProvider();
    const req: moduleInstallManager.ModuleInstallRequest =
      provider.createModuleInstallRequest(ctx);
    const addRet: moduleInstallManager.ReturnCode = req.addModule(PHONE_RUNTIME_HSP_MODULE);
    if (addRet !== moduleInstallManager.ReturnCode.SUCCESS) {
      return `ERR:${tr(`添加运行库下载任务失败（码 ${addRet}）`, `Failed to queue runtime module (code ${addRet})`, lang)}`;
    }

    let listenerRegistered: boolean = false;
    const progressCb = (data: moduleInstallManager.ModuleInstallSessionState): void => {
      const rawTotal: number = data.totalSize ?? 0;
      const rawDone: number = data.downloadedSize ?? 0;
      const total: number = rawTotal > 0 ? rawTotal : 0;
      const done: number = rawDone > 0 ? rawDone : 0;
      const pct: number = total > 0 ? Math.min(99, Math.round((done * 100) / total)) : 0;
      onProgress({
        percent: pct,
        downloadedMb: done / (1024 * 1024),
        totalMb: total / (1024 * 1024),
        statusText: data.taskStatus === moduleInstallManager.TaskStatus.INSTALLING
          ? tr('正在安装 Android 14 运行库组件...', 'Installing Android 14 runtime module...', lang)
          : tr(`正在下载 Android 14 运行库（${pct}%）...`, `Downloading Android 14 runtime (${pct}%)...`, lang),
      });
    };

    try {
      moduleInstallManager.on('moduleInstallStatus', progressCb, 300);
      listenerRegistered = true;
    } catch (_onErr) {
    }

    try {
      const state: moduleInstallManager.ModuleInstallSessionState =
        await moduleInstallManager.fetchModules(req);
      if (state.code === moduleInstallManager.RequestErrorCode.SUCCESS ||
          state.code === moduleInstallManager.RequestErrorCode.MODULE_ALREADY_EXISTS) {
        const finalBytes: number = state.totalSize ?? 0;
        onProgress({
          percent: 100,
          downloadedMb: finalBytes / (1024 * 1024),
          totalMb: finalBytes / (1024 * 1024),
          statusText: tr('Android 14 运行库已安装完成', 'Android 14 runtime installed', lang),
        });
        return 'OK';
      }
      return `ERR:${tr(`下载运行库失败（错误码 ${state.code}）`, `Runtime download failed (code ${state.code})`, lang)}`;
    } finally {
      if (listenerRegistered) {
        try {
          moduleInstallManager.off('moduleInstallStatus');
        } catch (_offErr) {
        }
      }
    }
  } catch (err) {
    hilog.error(0x0000, TAG, 'fetchPhoneRuntimeModule error: %{public}s', String(err));
    return `ERR:${tr(`按需下载不可用：${String(err)}`, `On-demand download unavailable: ${String(err)}`, lang)}`;
  }
}
