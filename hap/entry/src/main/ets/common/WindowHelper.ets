import { common, ConfigurationConstant } from '@kit.AbilityKit';
import { image } from '@kit.ImageKit';
import { fileIo } from '@kit.CoreFileKit';
import { display, window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { quickBarManager } from '@kit.DeskTopExtensionKit';

const TAG: string = 'SvboxWinHelper';

const slotWindows: Map<number, window.Window> = new Map<number, window.Window>();
const abilityWindows: Map<string, window.Window> = new Map<string, window.Window>();

export function registerAbilityWindow(token: string, win: window.Window): void {
  if (token.length > 0) {
    abilityWindows.set(token, win);
  }
}

export function unregisterAbilityWindow(token: string): void {
  if (token.length > 0) {
    abilityWindows.delete(token);
  }
}

export function getAbilityWindow(token: string): window.Window | undefined {
  return token.length > 0 ? abilityWindows.get(token) : undefined;
}

export function registerSlotWindow(slot: number, win: window.Window): void {
  if (slot >= 0) {
    slotWindows.set(slot, win);
  }
}

export function unregisterSlotWindow(slot: number): void {
  slotWindows.delete(slot);
}

export function getSlotWindow(slot: number): window.Window | undefined {
  return slotWindows.get(slot);
}

/**
 * Map Android ActivityInfo.SCREEN_ORIENTATION_* constant to HarmonyOS window.Orientation
 * so Tablet/Mobile Fusion windows match the Android app's native orientation behavior
 * (e.g. portrait-only apps stay portrait without landscape black bars, and fullscreen
 * landscape video players dynamically rotate to landscape).
 */
export function mapAndroidOrientationToOhos(androidOri: number): window.Orientation {
  switch (androidOri) {
    case 0: // SCREEN_ORIENTATION_LANDSCAPE
      return window.Orientation.LANDSCAPE;
    case 1: // SCREEN_ORIENTATION_PORTRAIT
      return window.Orientation.PORTRAIT;
    case 6: // SCREEN_ORIENTATION_SENSOR_LANDSCAPE
      return window.Orientation.AUTO_ROTATION_LANDSCAPE;
    case 7: // SCREEN_ORIENTATION_SENSOR_PORTRAIT
      return window.Orientation.AUTO_ROTATION_PORTRAIT;
    case 8: // SCREEN_ORIENTATION_REVERSE_LANDSCAPE
      return window.Orientation.LANDSCAPE_INVERTED;
    case 9: // SCREEN_ORIENTATION_REVERSE_PORTRAIT
      return window.Orientation.PORTRAIT_INVERTED;
    case 11: // SCREEN_ORIENTATION_USER_LANDSCAPE
      return window.Orientation.AUTO_ROTATION_LANDSCAPE_RESTRICTED;
    case 12: // SCREEN_ORIENTATION_USER_PORTRAIT
      return window.Orientation.AUTO_ROTATION_PORTRAIT_RESTRICTED;
    case 14: // SCREEN_ORIENTATION_LOCKED
      return window.Orientation.LOCKED;
    case 4: // SCREEN_ORIENTATION_SENSOR
    case 10: // SCREEN_ORIENTATION_FULL_SENSOR
      return window.Orientation.AUTO_ROTATION;
    default: // UNSPECIFIED (-1), USER (2), FULL_USER (13), etc.
      return window.Orientation.AUTO_ROTATION_UNSPECIFIED;
  }
}

export async function arrangeOpenWindows(mode: string): Promise<number> {
  const wins: window.Window[] = [];
  slotWindows.forEach((w: window.Window) => {
    wins.push(w);
  });
  if (wins.length === 0) return 0;

  let arranged: number = 0;
  const startX: number = 80;
  const startY: number = 72;
  if (mode === 'cascade') {
    for (let i: number = 0; i < wins.length; i++) {
      try {
        await wins[i].moveWindowTo(startX + i * 56, startY + i * 44);
        arranged += 1;
      } catch (_e) {
      }
    }
    return arranged;
  }

  // Grid / Side-by-side arrangement (MuMu-style)
  let curX: number = startX;
  const gap: number = 24;
  for (let i: number = 0; i < wins.length; i++) {
    try {
      const props: window.WindowProperties = wins[i].getWindowProperties();
      const w: number = props.windowRect.width > 200 ? props.windowRect.width : 820;
      await wins[i].moveWindowTo(curX, startY);
      curX += w + gap;
      arranged += 1;
    } catch (_e) {
    }
  }
  return arranged;
}

export function isColorDark(argb: number): boolean {
  const r: number = (argb >>> 16) & 0xff;
  const g: number = (argb >>> 8) & 0xff;
  const b: number = argb & 0xff;
  const lum: number = 0.299 * r + 0.587 * g + 0.114 * b;
  return lum < 148;
}

export function argbToHex(argb: number): string {
  const rgb: number = argb & 0xffffff;
  return '#' + rgb.toString(16).padStart(6, '0').toUpperCase();
}

export function applyImmersiveDecor(win: window.Window, heightVp: number, darkBg: boolean): number {
  let rightAvoidVp: number = 124;
  try {
    win.setWindowDecorVisible(false);
  } catch (err) {
    hilog.warn(0x0000, TAG, 'setWindowDecorVisible(false) warn: %{public}s', String(err));
  }
  try {
    win.setWindowDecorHeight(heightVp);
  } catch (err) {
    hilog.warn(0x0000, TAG, 'setWindowDecorHeight warn: %{public}s', String(err));
  }
  try {
    win.setWindowTitleMoveEnabled(true);
  } catch (_e) {
  }
  try {
    win.setDecorButtonStyle({
      colorMode: darkBg
        ? ConfigurationConstant.ColorMode.COLOR_MODE_DARK
        : ConfigurationConstant.ColorMode.COLOR_MODE_LIGHT,
    });
  } catch (_e) {
  }
  try {
    win.setWindowSystemBarProperties({
      statusBarContentColor: darkBg ? '#FFFFFF' : '#000000',
    }).catch(() => {});
  } catch (_e) {
  }
  try {
    const rect: window.TitleButtonRect = win.getTitleButtonRect();
    if (rect && rect.width > 0) {
      rightAvoidVp = Math.max(120, Math.ceil(rect.width + rect.right + 12));
    }
  } catch (_e) {
  }
  return rightAvoidVp;
}

export interface WindowSnapResult {
  width: number;
  height: number;
  resized: boolean;
}

/**
 * Snap a floating window with an immersive custom top toolbar (fixed height `barVp`)
 * so the stage area below the toolbar matches `guestW : guestH` pixel-accurately with
 * zero top/bottom or left/right black bars at any window size, and refresh
 * `setContentAspectRatio` to match the new size's slope for smooth subsequent drags.
 */
export async function snapWindowToStageAspect(
  win: window.Window,
  guestW: number,
  guestH: number,
  barVp: number,
  measuredChromePx?: number,
  explicitTargetW?: number
): Promise<WindowSnapResult> {
  let curW: number = 0;
  let curH: number = 0;
  try {
    const props: window.WindowProperties = win.getWindowProperties();
    curW = props.windowRect.width;
    curH = props.windowRect.height;
  } catch (_e) {
    return { width: 0, height: 0, resized: false };
  }
  try {
    const status: window.WindowStatusType = win.getWindowStatus();
    if (status !== window.WindowStatusType.FLOATING && status !== window.WindowStatusType.UNDEFINED) {
      return { width: curW, height: curH, resized: false };
    }
  } catch (_e) {
  }

  let chromePx: number = Math.round(barVp * 2);
  try {
    chromePx = Math.round(win.getUIContext().vp2px(barVp));
  } catch (_e) {
  }
  if (measuredChromePx !== undefined && measuredChromePx >= 0 && measuredChromePx < 300) {
    chromePx = Math.round(measuredChromePx);
  }

  let minW: number = 240;
  let minH: number = 240;
  let maxW: number = 0;
  let maxH: number = 0;
  try {
    const limits: window.WindowLimits = win.getWindowLimits();
    if (limits.minWidth !== undefined && limits.minWidth > 0) minW = limits.minWidth;
    if (limits.minHeight !== undefined && limits.minHeight > 0) minH = limits.minHeight;
    if (limits.maxWidth !== undefined && limits.maxWidth > 0) maxW = limits.maxWidth;
    if (limits.maxHeight !== undefined && limits.maxHeight > 0) maxH = limits.maxHeight;
  } catch (_e) {
  }

  let dispW: number = 0;
  let dispH: number = 0;
  try {
    const defDisp: display.Display = display.getDefaultDisplaySync();
    dispW = defDisp.width;
    dispH = defDisp.height;
    if (dispH > 400) {
      const capH: number = Math.floor(dispH * (explicitTargetW !== undefined ? 0.72 : 0.88));
      maxH = maxH > 0 ? Math.min(maxH, capH) : capH;
    }
    if (dispW > 600) {
      const capW: number = Math.floor(dispW * (explicitTargetW !== undefined ? 0.78 : 0.92));
      maxW = maxW > 0 ? Math.min(maxW, capW) : capW;
    }
  } catch (_e) {
  }

  const aspect: number = Math.max(1, guestW) / Math.max(1, guestH);
  const baseW: number = (explicitTargetW !== undefined && explicitTargetW > 0) ? explicitTargetW : curW;
  let targetW: number = Math.max(minW, Math.round(baseW));
  let targetH: number = Math.round(targetW / aspect) + chromePx;

  if (maxH > 0 && targetH > maxH) {
    targetH = maxH;
    targetW = Math.round(Math.max(1, targetH - chromePx) * aspect);
  }
  if (targetH < minH) {
    targetH = minH;
    targetW = Math.round(Math.max(1, targetH - chromePx) * aspect);
  }
  if (maxW > 0 && targetW > maxW) {
    targetW = maxW;
    targetH = Math.round(targetW / aspect) + chromePx;
  }
  if (targetW < minW) {
    targetW = minW;
    targetH = Math.round(targetW / aspect) + chromePx;
  }
  if (maxH > 0 && targetH > maxH) {
    targetH = maxH;
  }

  const ratio: number = targetW / Math.max(1, targetH);
  try {
    await win.setContentAspectRatio(ratio, false, false);
  } catch (_e) {
  }

  const needResize: boolean =
    (explicitTargetW !== undefined && explicitTargetW > 0) ||
    Math.abs(targetW - curW) >= 2 ||
    Math.abs(targetH - curH) >= 2;
  if (needResize) {
    try {
      await win.resize(targetW, targetH);
      if (explicitTargetW !== undefined && dispW > 600 && dispH > 400) {
        try {
          const afterProps: window.WindowProperties = win.getWindowProperties();
          let nx: number = afterProps.windowRect.left;
          let ny: number = afterProps.windowRect.top;
          const marginBottom: number = Math.max(72, Math.floor(dispH * 0.08));
          const marginRight: number = 24;
          let needMove: boolean = false;
          if (ny + targetH > dispH - marginBottom) {
            ny = Math.max(40, Math.floor((dispH - marginBottom - targetH) / 2));
            needMove = true;
          }
          if (nx + targetW > dispW - marginRight) {
            nx = Math.max(24, dispW - marginRight - targetW);
            needMove = true;
          }
          if (needMove) {
            await win.moveWindowTo(nx, ny);
          }
        } catch (_e2) {
        }
      }
      return { width: targetW, height: targetH, resized: true };
    } catch (_e) {
    }
  }
  return { width: curW, height: curH, resized: false };
}

export function updateDecorButtonTheme(win: window.Window | undefined, darkBg: boolean): void {
  if (!win) return;
  try {
    win.setDecorButtonStyle({
      colorMode: darkBg
        ? ConfigurationConstant.ColorMode.COLOR_MODE_DARK
        : ConfigurationConstant.ColorMode.COLOR_MODE_LIGHT,
    });
  } catch (_e) {
  }
  try {
    win.setWindowSystemBarProperties({
      statusBarContentColor: darkBg ? '#FFFFFF' : '#000000',
    }).catch(() => {});
  } catch (_e) {
  }
}

export async function decodeIconPixelMap(iconPath: string): Promise<image.PixelMap | undefined> {
  if (!iconPath || iconPath.length === 0) return undefined;
  try {
    if (!fileIo.accessSync(iconPath)) {
      return undefined;
    }
    const src: image.ImageSource = image.createImageSource(iconPath);
    const pm: image.PixelMap = await src.createPixelMap({
      desiredSize: { width: 256, height: 256 },
    });
    src.release();
    return pm;
  } catch (err) {
    hilog.warn(0x0000, TAG, 'decodeIconPixelMap(%s) failed: %{public}s', iconPath, String(err));
    return undefined;
  }
}

export async function applyMissionIconAndQuickBar(
  ctx: common.UIAbilityContext,
  win: window.Window,
  pkg: string,
  label: string,
  iconPath: string
): Promise<string> {
  const title: string = label && label.length > 0 ? label : pkg;
  try {
    await win.setWindowTitle(title);
  } catch (_e) {
  }
  try {
    await ctx.setMissionLabel(title);
  } catch (_e) {
  }

  const pm: image.PixelMap | undefined = await decodeIconPixelMap(iconPath);
  if (!pm) {
    return '';
  }

  try {
    await ctx.setMissionWindowIcon(pm);
    hilog.info(0x0000, TAG, 'setMissionWindowIcon ok for %{public}s', pkg);
  } catch (err) {
    hilog.warn(0x0000, TAG, 'setMissionWindowIcon warn for %{public}s: %{public}s', pkg, String(err));
  }

  const groupKey: string = `svbox_grp_${pkg}`;
  try {
    const supported: boolean = await quickBarManager.isQuickBarCapabilitySupported(ctx);
    if (supported) {
      try {
        await quickBarManager.addQuickBarGroup(ctx, {
          groupKey: groupKey,
          groupIcon: pm,
        });
      } catch (addErr) {
        // 1020210005 = Group already exists (safe to reuse)
        hilog.info(0x0000, TAG, 'addQuickBarGroup(%{public}s) note: %{public}s', groupKey, String(addErr));
      }
      const winId: number = win.getWindowProperties().id;
      await quickBarManager.setWindowToGroup(ctx, String(winId), groupKey);
      hilog.info(0x0000, TAG, 'setWindowToGroup(win=%{public}d, group=%{public}s) ok', winId, groupKey);
      try {
        pm.release();
      } catch (_e) {
      }
      return groupKey;
    }
  } catch (err) {
    hilog.warn(0x0000, TAG, 'quickBarManager group warn: %{public}s', String(err));
  }

  try {
    pm.release();
  } catch (_e) {
  }
  return '';
}

export async function cleanupQuickBarGroup(ctx: common.UIAbilityContext, groupKey: string): Promise<void> {
  if (!groupKey || groupKey.length === 0) return;
  try {
    await quickBarManager.deleteQuickBarGroup(ctx, groupKey);
  } catch (_e) {
  }
}
