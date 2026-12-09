import { common, Want } from '@kit.AbilityKit';
import { productViewManager } from '@kit.AppGalleryKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { AndroidAppItem, computeShortcutId } from './AppWindowPrefs';
import { getAppBundleName } from './UserDirHelper';
import { tr } from './I18n';

const TAG: string = 'SvboxShortcut';

export interface ShortcutOpResult {
  ok: boolean;
  code: number;
  message: string;
  limit: number;
}

export async function queryPinnedShortcutIds(): Promise<string[]> {
  try {
    const infos: productViewManager.PinShortcutInfo[] = await productViewManager.getPinShortcutInfos();
    const ids: string[] = [];
    for (let i: number = 0; i < infos.length; i++) {
      if (infos[i].shortcutId) {
        ids.push(infos[i].shortcutId);
      }
    }
    return ids;
  } catch (err) {
    const bErr: BusinessError = err as BusinessError;
    hilog.warn(0x0000, TAG, 'getPinShortcutInfos unavailable: code=%{public}d msg=%{public}s',
      bErr.code ?? -1, bErr.message ?? String(err));
    return [];
  }
}

export async function pinAndroidAppToDesktop(
  ctx: common.UIAbilityContext,
  app: AndroidAppItem,
  iconSandboxPath: string
): Promise<ShortcutOpResult> {
  const shortcutId: string = computeShortcutId(app.packageName);
  const label: string = (app.label && app.label.length > 0) ? app.label.substring(0, 250) : app.packageName;
  const want: Want = {
    bundleName: getAppBundleName(),
    moduleName: 'entry',
    abilityName: 'AppWindowAbility',
    parameters: {
      'androidPkg': app.packageName,
      'androidComp': app.component,
      'androidLabel': label,
      'fromDesktopShortcut': '1',
    }
  };

  try {
    const checkRes: productViewManager.CheckShortcutResult =
      await productViewManager.checkPinShortcutPermitted(
        ctx,
        shortcutId,
        want,
        label,
        iconSandboxPath,
        ''
      );
    const tid: string = checkRes.tid ?? '';
    const limit: number = checkRes.limit ?? 10;
    if (checkRes.code !== 0 || tid.length === 0) {
      hilog.warn(0x0000, TAG, 'checkPinShortcutPermitted denied code=%{public}d', checkRes.code);
      return {
        ok: false,
        code: checkRes.code,
        message: tr(
          '暂时无法添加桌面快捷方式，请检查系统权限设置后重试',
          'Unable to add desktop shortcut right now. Please check system permissions and try again.'
        ),
        limit: limit,
      };
    }
    await productViewManager.requestNewPinShortcut(ctx, tid);
    hilog.info(0x0000, TAG, 'Pinned desktop shortcut %{public}s -> %{public}s', shortcutId, app.packageName);
    return {
      ok: true,
      code: 0,
      message: tr(`已将「${label}」添加到桌面`, `Added "${label}" to desktop`),
      limit: limit,
    };
  } catch (err) {
    const bErr: BusinessError = err as BusinessError;
    const code: number = bErr.code ?? -1;
    let hint: string = tr('添加到桌面失败，请稍后重试', 'Failed to add desktop shortcut. Please try again later.');
    if (code === 1006620003) {
      hint = tr(`「${label}」桌面图标已存在`, `A desktop shortcut for "${label}" already exists`);
    } else if (code === 1006620004) {
      hint = tr(
        '桌面快捷方式已达 10 个上限，请先移除旧图标',
        'Desktop shortcut limit (10) reached. Please remove an existing icon first.'
      );
    } else if (code === 1006620007) {
      hint = tr('已取消添加到桌面', 'Cancelled adding to desktop');
    } else if (code === 1006620005) {
      hint = tr(
        '系统暂不允许创建桌面快捷方式，请检查应用签名或安全设置',
        'System blocked shortcut creation. Please verify app signature or security settings.'
      );
    }
    hilog.warn(0x0000, TAG, 'pinAndroidAppToDesktop failed code=%{public}d msg=%{public}s', code, bErr.message ?? String(err));
    return { ok: false, code: code, message: hint, limit: 10 };
  }
}

export async function removeAndroidAppShortcut(
  ctx: common.UIAbilityContext,
  pkg: string
): Promise<ShortcutOpResult> {
  const shortcutId: string = computeShortcutId(pkg);
  try {
    await productViewManager.removePinShortcut(ctx, shortcutId);
    hilog.info(0x0000, TAG, 'Removed desktop shortcut %{public}s', shortcutId);
    return { ok: true, code: 0, message: tr('已移除桌面图标', 'Removed desktop shortcut'), limit: 10 };
  } catch (err) {
    const bErr: BusinessError = err as BusinessError;
    const code: number = bErr.code ?? -1;
    hilog.warn(0x0000, TAG, 'removePinShortcut failed code=%{public}d msg=%{public}s',
      code, bErr.message ?? String(err));
    return {
      ok: false,
      code: code,
      message: tr('移除桌面图标失败，请稍后重试', 'Failed to remove desktop shortcut. Please try again later.'),
      limit: 10,
    };
  }
}
