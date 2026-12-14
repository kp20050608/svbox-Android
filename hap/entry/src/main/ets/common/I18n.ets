import { i18n } from '@kit.LocalizationKit';

export type AppLangPref = 'auto' | 'zh' | 'en';
export type ResolvedLang = 'zh' | 'en';

export function normalizeLangPref(pref: string | undefined): AppLangPref {
  if (pref === 'zh' || pref === 'en' || pref === 'auto') {
    return pref;
  }
  return 'auto';
}

export function detectSystemLang(): ResolvedLang {
  try {
    const sysLang: string = i18n.System.getSystemLanguage();
    if (sysLang && sysLang.toLowerCase().startsWith('zh')) {
      return 'zh';
    }
    if (sysLang && sysLang.length > 0) {
      return 'en';
    }
  } catch (_e) {
  }
  return 'zh';
}

export function resolveLang(pref?: string): ResolvedLang {
  const norm: AppLangPref = normalizeLangPref(pref);
  if (norm === 'zh') return 'zh';
  if (norm === 'en') return 'en';
  return detectSystemLang();
}

export function initAppLang(pref?: string): ResolvedLang {
  const norm: AppLangPref = normalizeLangPref(pref);
  const resolved: ResolvedLang = resolveLang(norm);
  AppStorage.setOrCreate<string>('appLangPref', norm);
  AppStorage.setOrCreate<string>('appLang', resolved);
  return resolved;
}

export function getAppLang(): ResolvedLang {
  const stored: string | undefined = AppStorage.get<string>('appLang');
  if (stored === 'en') return 'en';
  if (stored === 'zh') return 'zh';
  return detectSystemLang();
}

export function isEn(lang?: string): boolean {
  const cur: string = (lang === 'zh' || lang === 'en') ? lang : getAppLang();
  return cur === 'en';
}

export function tr(zh: string, en: string, lang?: string): string {
  return isEn(lang) ? en : zh;
}

export function formatLangPrefLabel(pref: string | undefined, lang?: string): string {
  const norm: AppLangPref = normalizeLangPref(pref);
  if (norm === 'zh') return '简体中文';
  if (norm === 'en') return 'English';
  return tr('跟随系统', 'Follow System', lang);
}

/**
 * Maps internal C++ / runtime status strings into clean, user-facing bilingual text
 * so developer jargon (e.g. "Zygote64 -> system_server -> Launcher3", "SIGSTOP",
 * "linkerconfig", "propd") never leaks into the UI.
 */
export function localizeRuntimeStatus(
  rawStatus: string,
  running: boolean,
  wmAgentReady: boolean,
  paused: boolean,
  lang?: string
): string {
  const raw: string = (rawStatus ?? '').trim();
  const low: string = raw.toLowerCase();

  if (raw.includes('正在自动恢复系统核心') || low.includes('err_uexec_respawn')) {
    return tr('正在自动恢复系统核心...', 'Recovering Android core...', lang);
  }
  if (low.includes('zygote') && (raw.includes('异常') || low.includes('exit') || low.includes('died') || low.includes('crash'))) {
    return tr('系统核心意外退出，请重启设备', 'Android core exited unexpectedly, please restart', lang);
  }
  if (low.includes('missing') || low.includes('not found') || raw.includes('缺少')) {
    return tr('缺少系统运行组件，请检查固件管理', 'Missing runtime components, please check Firmware Manager', lang);
  }
  if (!running) {
    if (low === 'stopped' || raw === '已停止') {
      return tr('已停止', 'Stopped', lang);
    }
    return tr('就绪', 'Ready', lang);
  }
  if (paused || low.includes('paused') || low.includes('sigstop')) {
    return tr('已暂停（节能中）', 'Paused (Power Saving)', lang);
  }
  if (wmAgentReady || low.startsWith('running')) {
    return tr('运行中', 'Running', lang);
  }
  if (low.includes('linkerconfig') || low.includes('staging') || low.includes('inject')) {
    return tr('正在准备运行环境...', 'Preparing runtime environment...', lang);
  }
  if (low.includes('propd') || low.includes('binder')) {
    return tr('正在启动系统核心服务...', 'Starting core system services...', lang);
  }
  if (low.includes('booting') || low.includes('starting') || raw.includes('启动')) {
    return tr('正在启动 Android 14...', 'Starting Android 14...', lang);
  }
  if (low === 'idle' || raw === '' || raw === '就绪') {
    return tr('就绪', 'Ready', lang);
  }
  return tr('正在启动 Android 14...', 'Starting Android 14...', lang);
}
