import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';
import { Environment, fileIo, fileShare, fileUri, picker } from '@kit.CoreFileKit';
import { photoAccessHelper } from '@kit.MediaLibraryKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import native from 'libentry.so';

const TAG: string = 'SvboxUserDir';
const FOLDER_OBTAIN_SYSCAP: string = 'SystemCapability.FileManagement.File.Environment.FolderObtain';
const FOLDER_AUTH_SYSCAP: string = 'SystemCapability.FileManagement.AppFileService.FolderAuthorization';
const BUNDLE_NAME: string = 'org.svbox.android';

export interface PersistedMountEntry {
  id: string;
  name: string;
  uri: string;
  hostPath: string;
  guestSubdir: string;
  enabled: boolean;
}

export function supportsPublicDirObtain(): boolean {
  try {
    return canIUse(FOLDER_OBTAIN_SYSCAP);
  } catch (_e) {
    return false;
  }
}

export function supportsFolderPersist(): boolean {
  try {
    return canIUse(FOLDER_AUTH_SYSCAP);
  } catch (_e) {
    return false;
  }
}

let cachedBundleName: string = '';

export function getAppBundleName(): string {
  if (cachedBundleName.length > 0) {
    return cachedBundleName;
  }
  try {
    const info: bundleManager.BundleInfo = bundleManager.getBundleInfoForSelfSync(
      bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT
    );
    if (info && info.name && info.name.length > 0) {
      cachedBundleName = info.name;
      return cachedBundleName;
    }
  } catch (_e) {
  }
  return BUNDLE_NAME;
}

export function getAppDownloadDirPath(): string {
  try {
    const uri: string = `file://docs/storage/Users/currentUser/Download/${getAppBundleName()}`;
    const resolved: string = new fileUri.FileUri(uri).path;
    if (resolved && resolved.length > 0) {
      return resolved;
    }
  } catch (_e) {
  }
  return `/storage/Users/currentUser/Download/${BUNDLE_NAME}`;
}

export function getPublicDownloadRoot(): string {
  if (supportsPublicDirObtain()) {
    try {
      const p: string = Environment.getUserDownloadDir();
      if (p && p.length > 0) {
        return p;
      }
    } catch (_e) {
    }
  }
  return '';
}

export function getPublicDocumentsRoot(): string {
  if (supportsPublicDirObtain()) {
    try {
      const p: string = Environment.getUserDocumentDir();
      if (p && p.length > 0) {
        return p;
      }
    } catch (_e) {
    }
  }
  return '';
}

export function getPublicDesktopRoot(): string {
  if (supportsPublicDirObtain()) {
    try {
      const p: string = Environment.getUserDesktopDir();
      if (p && p.length > 0) {
        return p;
      }
    } catch (_e) {
    }
  }
  return '';
}

export function isDirWritable(dirPath: string): boolean {
  if (!dirPath || dirPath.length === 0) return false;
  try {
    if (!native.ensureDir(dirPath)) {
      return false;
    }
    return fileIo.accessSync(dirPath, fileIo.AccessModeType.WRITE);
  } catch (_e) {
    return false;
  }
}

export async function requestSinglePermission(ctx: common.UIAbilityContext, perm: Permissions): Promise<boolean> {
  try {
    const atManager: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
    const res = await atManager.requestPermissionsFromUser(ctx, [perm]);
    return !!(res && res.authResults && res.authResults.length > 0 && res.authResults[0] === 0);
  } catch (e) {
    hilog.warn(0x0000, TAG, 'requestSinglePermission %{public}s failed: %{public}s', String(perm), String(e));
    return false;
  }
}

export async function requestClipboardPermission(ctx: common.UIAbilityContext): Promise<boolean> {
  return requestSinglePermission(ctx, 'ohos.permission.READ_PASTEBOARD');
}

export async function requestWriteImagePermission(ctx: common.UIAbilityContext): Promise<boolean> {
  return requestSinglePermission(ctx, 'ohos.permission.WRITE_IMAGEVIDEO');
}

export async function requestDesktopDirPermission(ctx: common.UIAbilityContext): Promise<boolean> {
  if (!supportsPublicDirObtain()) return false;
  return requestSinglePermission(ctx, 'ohos.permission.READ_WRITE_DESKTOP_DIRECTORY');
}

export async function requestDownloadDirPermission(ctx: common.UIAbilityContext): Promise<boolean> {
  if (!supportsPublicDirObtain()) return false;
  return requestSinglePermission(ctx, 'ohos.permission.READ_WRITE_DOWNLOAD_DIRECTORY');
}

export async function requestDocumentsDirPermission(ctx: common.UIAbilityContext): Promise<boolean> {
  if (!supportsPublicDirObtain()) return false;
  return requestSinglePermission(ctx, 'ohos.permission.READ_WRITE_DOCUMENTS_DIRECTORY');
}

export async function requestPublicDirPermissions(ctx: common.UIAbilityContext): Promise<boolean> {
  if (!supportsPublicDirObtain()) {
    return false;
  }
  try {
    const atManager: abilityAccessCtrl.AtManager = abilityAccessCtrl.createAtManager();
    const perms: Array<Permissions> = [
      'ohos.permission.READ_WRITE_DOWNLOAD_DIRECTORY',
      'ohos.permission.READ_WRITE_DOCUMENTS_DIRECTORY',
    ];
    const res = await atManager.requestPermissionsFromUser(ctx, perms);
    if (res && res.authResults && res.authResults.length > 0) {
      const downloadGranted: boolean = res.authResults[0] === 0;
      const docsGranted: boolean = res.authResults.length > 1 && res.authResults[1] === 0;
      hilog.info(0x0000, TAG, 'Public dir auth result: download=%{public}d docs=%{public}d',
        downloadGranted ? 1 : 0, docsGranted ? 1 : 0);
      return downloadGranted || docsGranted;
    }
  } catch (e) {
    hilog.warn(0x0000, TAG, 'requestPublicDirPermissions skipped: %{public}s', String(e));
  }
  return false;
}

export async function authorizeAppDownloadDir(ctx: common.UIAbilityContext): Promise<string> {
  try {
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
    const saveOpts: picker.DocumentSaveOptions = new picker.DocumentSaveOptions();
    saveOpts.pickerMode = picker.DocumentPickerMode.DOWNLOAD;
    const uris: Array<string> = await docPicker.save(saveOpts);
    if (uris && uris.length > 0 && uris[0].length > 0) {
      const path: string = new fileUri.FileUri(uris[0]).path;
      if (path && path.length > 0) {
        return path;
      }
    }
  } catch (e) {
    hilog.warn(0x0000, TAG, 'authorizeAppDownloadDir failed: %{public}s', String(e));
  }
  return '';
}

export async function ensurePublicDownloadAccess(ctx: common.UIAbilityContext): Promise<string> {
  if (supportsPublicDirObtain()) {
    const granted: boolean = await requestPublicDirPermissions(ctx);
    if (granted) {
      const dlRoot: string = getPublicDownloadRoot();
      if (dlRoot.length > 0 && isDirWritable(`${dlRoot}/svbox-backups`)) {
        return dlRoot;
      }
    }
  }
  const appDl: string = await authorizeAppDownloadDir(ctx);
  if (appDl.length > 0 && isDirWritable(appDl)) {
    return appDl;
  }
  return '';
}

function sanitizeMountSubdirName(raw: string): string {
  const trimmed: string = raw.trim();
  let out: string = '';
  for (let i: number = 0; i < trimmed.length; i++) {
    const ch: string = trimmed.charAt(i);
    if (ch !== '/' && ch !== '\\' && ch !== ':' && ch !== '\n' && ch !== '\r' && ch !== '\0') {
      out += ch;
    }
  }
  return out.length > 0 ? out.substring(0, 48) : 'SharedFolder';
}

/**
 * Lets the user pick an arbitrary HarmonyOS folder via DocumentViewPicker(FOLDER)
 * and persists RW access across restarts using FILE_ACCESS_PERSIST.
 */
export async function pickAndPersistFolder(ctx: common.UIAbilityContext): Promise<PersistedMountEntry | undefined> {
  try {
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
    const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
    opts.selectMode = picker.DocumentSelectMode.FOLDER;
    opts.maxSelectNumber = 1;
    const uris: Array<string> = await docPicker.select(opts);
    if (!uris || uris.length === 0 || uris[0].length === 0) {
      return undefined;
    }
    const uri: string = uris[0];
    if (supportsFolderPersist()) {
      try {
        const policy: fileShare.PolicyInfo = {
          uri: uri,
          operationMode: fileShare.OperationMode.READ_MODE | fileShare.OperationMode.WRITE_MODE,
        };
        await fileShare.persistPermission([policy]);
        await fileShare.activatePermission([policy]);
      } catch (pe) {
        hilog.warn(0x0000, TAG, 'persistPermission warning: %{public}s', String(pe));
      }
    }
    const hostPath: string = new fileUri.FileUri(uri).path;
    if (!hostPath || hostPath.length === 0) {
      return undefined;
    }
    const segs: string[] = hostPath.split('/').filter((s: string): boolean => s.length > 0);
    const baseName: string = segs.length > 0 ? segs[segs.length - 1] : 'Folder';
    const cleanName: string = sanitizeMountSubdirName(baseName);
    return {
      id: `mnt_${Date.now()}`,
      name: cleanName,
      uri: uri,
      hostPath: hostPath,
      guestSubdir: cleanName,
      enabled: true,
    };
  } catch (e) {
    hilog.error(0x0000, TAG, 'pickAndPersistFolder failed: %{public}s', String(e));
    return undefined;
  }
}

export async function activatePersistedFolders(entries: PersistedMountEntry[]): Promise<void> {
  if (!supportsFolderPersist() || !entries || entries.length === 0) return;
  const policies: Array<fileShare.PolicyInfo> = [];
  for (let i: number = 0; i < entries.length; i++) {
    const item: PersistedMountEntry = entries[i];
    if (item.enabled && item.uri && item.uri.length > 0) {
      policies.push({
        uri: item.uri,
        operationMode: fileShare.OperationMode.READ_MODE | fileShare.OperationMode.WRITE_MODE,
      });
    }
  }
  if (policies.length === 0) return;
  try {
    await fileShare.activatePermission(policies);
    hilog.info(0x0000, TAG, 'Activated %{public}d persisted folder mounts', policies.length);
  } catch (e) {
    hilog.warn(0x0000, TAG, 'activatePersistedFolders partial/error: %{public}s', String(e));
  }
}

export async function revokePersistedFolder(uri: string): Promise<void> {
  if (!supportsFolderPersist() || !uri || uri.length === 0) return;
  try {
    const policy: fileShare.PolicyInfo = {
      uri: uri,
      operationMode: fileShare.OperationMode.READ_MODE | fileShare.OperationMode.WRITE_MODE,
    };
    await fileShare.revokePermission([policy]);
  } catch (_e) {
  }
}

export function resolveBestBackupDir(filesDir: string, preferred?: string): string {
  const pref: string = (preferred ?? '').trim();
  if (pref.length > 0 && isDirWritable(pref)) {
    return pref;
  }
  const dlRoot: string = getPublicDownloadRoot();
  if (dlRoot.length > 0) {
    const cand: string = `${dlRoot}/svbox-backups`;
    if (isDirWritable(cand)) {
      return cand;
    }
  }
  const appDl: string = getAppDownloadDirPath();
  if (appDl.length > 0) {
    const cand: string = `${appDl}/backups`;
    if (isDirWritable(cand)) {
      return cand;
    }
  }
  const sandboxFallback: string = filesDir.length > 0 ? `${filesDir}/backups` : '/data/storage/el2/base/haps/entry/files/backups';
  native.ensureDir(sandboxFallback);
  return sandboxFallback;
}

export function resolveBestShareDir(filesDir: string): string {
  const dlRoot: string = getPublicDownloadRoot();
  if (dlRoot.length > 0) {
    const cand: string = `${dlRoot}/svbox-share`;
    if (isDirWritable(cand)) {
      return cand;
    }
  }
  const appDl: string = getAppDownloadDirPath();
  if (appDl.length > 0) {
    const cand: string = `${appDl}/share`;
    if (isDirWritable(cand)) {
      return cand;
    }
  }
  const sandboxFallback: string = filesDir.length > 0 ? `${filesDir}/share` : '/data/storage/el2/base/haps/entry/files/share';
  native.ensureDir(sandboxFallback);
  return sandboxFallback;
}

function streamCopyFd(srcFd: number, dstFd: number): void {
  const chunkSize: number = 1024 * 1024;
  const buf: ArrayBuffer = new ArrayBuffer(chunkSize);
  let totalRead: number = 0;
  try {
    while (true) {
      const n: number = fileIo.readSync(srcFd, buf);
      if (n <= 0) break;
      fileIo.writeSync(dstFd, buf, { length: n });
      totalRead += n;
    }
  } catch (e) {
    hilog.error(0x0000, TAG, 'streamCopyFd error after %{public}d bytes: %{public}s', totalRead, String(e));
    throw new Error(String(e));
  }
  hilog.info(0x0000, TAG, 'streamCopyFd copied %{public}d bytes', totalRead);
}

export function copyUriToLocalFile(srcUri: string, dstFilePath: string): boolean {
  try {
    const src: fileIo.File = fileIo.openSync(srcUri, fileIo.OpenMode.READ_ONLY);
    try {
      const dst: fileIo.File = fileIo.openSync(
        dstFilePath,
        fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC
      );
      try {
        streamCopyFd(src.fd, dst.fd);
      } finally {
        fileIo.closeSync(dst);
      }
    } finally {
      fileIo.closeSync(src);
    }
    return true;
  } catch (e) {
    hilog.error(0x0000, TAG, 'copyUriToLocalFile failed: %{public}s', String(e));
    return false;
  }
}

export async function exportFileViaPicker(
  ctx: common.UIAbilityContext,
  srcFilePath: string,
  suggestedName: string
): Promise<boolean> {
  try {
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
    const saveOpts: picker.DocumentSaveOptions = new picker.DocumentSaveOptions();
    saveOpts.newFileNames = [suggestedName];
    const uris: Array<string> = await docPicker.save(saveOpts);
    if (!uris || uris.length === 0 || uris[0].length === 0) {
      return false;
    }
    const src: fileIo.File = fileIo.openSync(srcFilePath, fileIo.OpenMode.READ_ONLY);
    try {
      const dst: fileIo.File = fileIo.openSync(
        uris[0],
        fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC
      );
      try {
        streamCopyFd(src.fd, dst.fd);
      } finally {
        fileIo.closeSync(dst);
      }
    } finally {
      fileIo.closeSync(src);
    }
    return true;
  } catch (e) {
    hilog.error(0x0000, TAG, 'exportFileViaPicker failed: %{public}s', String(e));
    return false;
  }
}

export async function importFileViaPicker(
  ctx: common.UIAbilityContext,
  dstFilePath: string,
  fileSuffixFilters: string[]
): Promise<string> {
  try {
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
    const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
    opts.maxSelectNumber = 1;
    if (fileSuffixFilters.length > 0) {
      opts.fileSuffixFilters = fileSuffixFilters;
    }
    const uris: Array<string> = await docPicker.select(opts);
    if (!uris || uris.length === 0 || uris[0].length === 0) {
      return '';
    }
    const uri: string = uris[0];
    const parts: string[] = uri.split('/');
    let displayName: string = parts.length > 0 ? parts[parts.length - 1] : 'file';
    try {
      displayName = decodeURIComponent(displayName);
    } catch (_e) {
    }
    if (!copyUriToLocalFile(uri, dstFilePath)) {
      return '';
    }
    return displayName;
  } catch (e) {
    hilog.error(0x0000, TAG, 'importFileViaPicker failed: %{public}s', String(e));
    return '';
  }
}

export async function importMultipleFilesToDir(
  ctx: common.UIAbilityContext,
  dstDir: string,
  maxSelect: number = 9,
  fileSuffixFilters: string[] = []
): Promise<string[]> {
  const imported: string[] = [];
  try {
    native.ensureDir(dstDir);
    const docPicker: picker.DocumentViewPicker = new picker.DocumentViewPicker(ctx);
    const opts: picker.DocumentSelectOptions = new picker.DocumentSelectOptions();
    opts.maxSelectNumber = maxSelect;
    if (fileSuffixFilters.length > 0) {
      opts.fileSuffixFilters = fileSuffixFilters;
    }
    const uris: Array<string> = await docPicker.select(opts);
    if (!uris || uris.length === 0) return imported;
    for (let i: number = 0; i < uris.length; i++) {
      const uri: string = uris[i];
      const parts: string[] = uri.split('/');
      let name: string = parts.length > 0 ? parts[parts.length - 1] : `file_${Date.now()}_${i}`;
      try {
        name = decodeURIComponent(name);
      } catch (_e) {
      }
      const clean: string = sanitizeMountSubdirName(name);
      const dstPath: string = `${dstDir}/${clean}`;
      if (copyUriToLocalFile(uri, dstPath)) {
        imported.push(clean);
      }
    }
  } catch (e) {
    hilog.error(0x0000, TAG, 'importMultipleFilesToDir failed: %{public}s', String(e));
  }
  return imported;
}

/**
 * Picks photos/videos from HarmonyOS Gallery via zero-permission PhotoViewPicker
 * and copies them into dstDir. Returns copied filenames.
 */
export async function pickPhotosToDir(
  ctx: common.UIAbilityContext,
  dstDir: string,
  maxSelect: number = 9,
  mimeFilter: string = ''
): Promise<string[]> {
  const imported: string[] = [];
  try {
    native.ensureDir(dstDir);
    const photoPicker: photoAccessHelper.PhotoViewPicker = new photoAccessHelper.PhotoViewPicker();
    const opts: photoAccessHelper.PhotoSelectOptions = new photoAccessHelper.PhotoSelectOptions();
    opts.maxSelectNumber = maxSelect;
    const low: string = mimeFilter.toLowerCase();
    if (low.startsWith('image/')) {
      opts.MIMEType = photoAccessHelper.PhotoViewMIMETypes.IMAGE_TYPE;
    } else if (low.startsWith('video/')) {
      opts.MIMEType = photoAccessHelper.PhotoViewMIMETypes.VIDEO_TYPE;
    } else {
      opts.MIMEType = photoAccessHelper.PhotoViewMIMETypes.IMAGE_VIDEO_TYPE;
    }
    const res: photoAccessHelper.PhotoSelectResult = await photoPicker.select(opts);
    if (!res || !res.photoUris || res.photoUris.length === 0) {
      return imported;
    }
    for (let i: number = 0; i < res.photoUris.length; i++) {
      const uri: string = res.photoUris[i];
      const parts: string[] = uri.split('/');
      let name: string = parts.length > 0 ? parts[parts.length - 1] : `media_${Date.now()}_${i}.jpg`;
      try {
        name = decodeURIComponent(name);
      } catch (_e) {
      }
      const clean: string = sanitizeMountSubdirName(name);
      const dstPath: string = `${dstDir}/${clean}`;
      if (copyUriToLocalFile(uri, dstPath)) {
        imported.push(clean);
      }
    }
  } catch (e) {
    hilog.error(0x0000, TAG, 'pickPhotosToDir failed: %{public}s', String(e));
  }
  return imported;
}

/**
 * Saves an image or video file directly to HarmonyOS Gallery using WRITE_IMAGEVIDEO.
 */
export async function saveMediaToHostGallery(
  ctx: common.UIAbilityContext,
  srcFilePath: string,
  extRaw: string
): Promise<boolean> {
  try {
    const ext: string = extRaw.replace('.', '').toLowerCase();
    const isVideo: boolean = ext === 'mp4' || ext === 'mov' || ext === 'mkv' || ext === 'webm';
    const mediaType: photoAccessHelper.PhotoType = isVideo
      ? photoAccessHelper.PhotoType.VIDEO
      : photoAccessHelper.PhotoType.IMAGE;
    const helper: photoAccessHelper.PhotoAccessHelper = photoAccessHelper.getPhotoAccessHelper(ctx);
    const uri: string = await helper.createAsset(mediaType, ext.length > 0 ? ext : 'jpg');
    if (!uri || uri.length === 0) return false;
    const src: fileIo.File = fileIo.openSync(srcFilePath, fileIo.OpenMode.READ_ONLY);
    try {
      const dst: fileIo.File = fileIo.openSync(uri, fileIo.OpenMode.READ_WRITE);
      try {
        streamCopyFd(src.fd, dst.fd);
      } finally {
        fileIo.closeSync(dst);
      }
    } finally {
      fileIo.closeSync(src);
    }
    return true;
  } catch (e) {
    hilog.warn(0x0000, TAG, 'saveMediaToHostGallery failed: %{public}s', String(e));
    return false;
  }
}
