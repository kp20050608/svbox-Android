import { http } from '@kit.NetworkKit';
import { fileIo } from '@kit.CoreFileKit';
import native from 'libentry.so';
import { tr } from './I18n';

export interface ImageItemStatus {
  id: string;
  installed: boolean;
  installedPath: string;
  installedMb: number;
  canDeleteInstalled: boolean;
  hasArchive: boolean;
  archivePath: string;
  archiveMb: number;
  supports32Bit: boolean;
}

export interface ImageDownloadProgress {
  itemId: string;
  phase: string;      // 'downloading' | 'extracting' | 'done' | 'error' | 'cancelled'
  percent: number;    // 0..100
  receivedMb: number;
  totalMb: number;
  detail: string;
}

interface MicrogApkEntry {
  fileName: string;
  url: string;
  destRel: string;
  estBytes: number;
}

interface DockerTokenResp {
  token?: string;
  access_token?: string;
}

interface DockerPlatform {
  architecture?: string;
  os?: string;
}

interface DockerManifestEntry {
  digest?: string;
  platform?: DockerPlatform;
}

interface DockerLayerEntry {
  digest?: string;
  size?: number;
  mediaType?: string;
}

interface DockerManifestResp {
  manifests?: DockerManifestEntry[];
  layers?: DockerLayerEntry[];
}

interface ErrLike {
  code?: number;
  message?: string;
}

interface OciMirrorEndpoint {
  nameZh: string;
  nameEn: string;
  registry: string;
  authUrl: string;
  service: string;
}

const OCI_MIRRORS: OciMirrorEndpoint[] = [
  {
    nameZh: '国内高速源 1',
    nameEn: 'CN Mirror 1',
    registry: 'https://docker.m.daocloud.io',
    authUrl: 'https://m.daocloud.io/auth/token',
    service: 'docker.m.daocloud.io',
  },
  {
    nameZh: '国内高速源 2',
    nameEn: 'CN Mirror 2',
    registry: 'https://docker.1ms.run',
    authUrl: 'https://docker.1ms.run/openapi/v1/auth/token',
    service: 'docker.1ms.run',
  },
  {
    nameZh: '国际官方源',
    nameEn: 'Global Official',
    registry: 'https://registry-1.docker.io',
    authUrl: 'https://auth.docker.io/token',
    service: 'registry.docker.io',
  },
];

export const REDROID14_64_REPO: string = 'redroid/redroid';
export const REDROID14_64_TAG: string = '14.0.0_64only-latest';
export const REDROID14_64_EST_BYTES: number = 674548000;

export const REDROID14_3264_REPO: string = 'redroid/redroid';
export const REDROID14_3264_TAG: string = '14.0.0-latest';
export const REDROID14_3264_EST_BYTES: number = 800419000;

export const AOSP14_PLAY_URL: string =
  'https://dl.google.com/android/repository/sys-img/google_apis_playstore/arm64-v8a-34_r14.zip';
export const AOSP14_PLAY_EST_BYTES: number = 1548905381;

export const MINDTHEGAPPS14_URL: string =
  'https://github.com/MindTheGapps/14.0.0-arm64/releases/download/MindTheGapps-14.0.0-arm64-20250203_200051/MindTheGapps-14.0.0-arm64-20250203_200051.zip';
export const MINDTHEGAPPS14_EST_BYTES: number = 432000000;

/**
 * Toggle for showing online GMS / microG download actions alongside Local Import.
 * Set to false when cutting a local-import-only commercial store build.
 */
export const GMS_ONLINE_DOWNLOAD_ENABLED: boolean = true;

const MICROG_APKS: MicrogApkEntry[] = [
  {
    fileName: 'com.google.android.gms-252432036.apk',
    url: 'https://microg.org/fdroid/repo/com.google.android.gms-252432036.apk',
    destRel: 'system/priv-app/GmsCore/GmsCore.apk',
    estBytes: 108520063,
  },
  {
    fileName: 'com.google.android.gsf-8.apk',
    url: 'https://microg.org/fdroid/repo/com.google.android.gsf-8.apk',
    destRel: 'system/priv-app/GoogleServicesFramework/GoogleServicesFramework.apk',
    estBytes: 21872,
  },
  {
    fileName: 'com.android.vending-84022636.apk',
    url: 'https://microg.org/fdroid/repo/com.android.vending-84022636.apk',
    destRel: 'system/priv-app/Phonesky/Phonesky.apk',
    estBytes: 4212484,
  },
];

const MICROG_PRIVAPP_XML: string =
  '<?xml version="1.0" encoding="utf-8"?>\n' +
  '<permissions>\n' +
  '  <privapp-permissions package="com.google.android.gms">\n' +
  '    <permission name="android.permission.FAKE_PACKAGE_SIGNATURE" />\n' +
  '    <permission name="android.permission.INSTALL_LOCATION_PROVIDER" />\n' +
  '    <permission name="android.permission.CHANGE_DEVICE_IDLE_TEMP_WHITELIST" />\n' +
  '    <permission name="android.permission.UPDATE_APP_OPS_STATS" />\n' +
  '    <permission name="android.permission.MANAGE_USERS" />\n' +
  '    <permission name="android.permission.INTERACT_ACROSS_USERS" />\n' +
  '    <permission name="android.permission.READ_PRIVILEGED_PHONE_STATE" />\n' +
  '    <permission name="android.permission.NETWORK_SCAN" />\n' +
  '    <permission name="android.permission.ACCESS_NETWORK_CONDITIONS" />\n' +
  '    <permission name="android.permission.START_ACTIVITIES_FROM_BACKGROUND" />\n' +
  '  </privapp-permissions>\n' +
  '  <privapp-permissions package="com.google.android.gsf">\n' +
  '    <permission name="android.permission.INTERACT_ACROSS_USERS" />\n' +
  '    <permission name="android.permission.MANAGE_USERS" />\n' +
  '  </privapp-permissions>\n' +
  '  <privapp-permissions package="com.android.vending">\n' +
  '    <permission name="android.permission.FAKE_PACKAGE_SIGNATURE" />\n' +
  '    <permission name="android.permission.INSTALL_PACKAGES" />\n' +
  '    <permission name="android.permission.DELETE_PACKAGES" />\n' +
  '  </privapp-permissions>\n' +
  '</permissions>\n';

function pathExistsSync(p: string): boolean {
  if (p.length === 0) return false;
  try {
    return fileIo.accessSync(p);
  } catch (_e) {
    return false;
  }
}

function fileSizeSync(p: string): number {
  if (p.length === 0) return 0;
  try {
    const st: fileIo.Stat = fileIo.statSync(p);
    return st.size;
  } catch (_e) {
    return 0;
  }
}

function formatErrorMsg(e: Object | string | undefined): string {
  if (e === undefined) return tr('未知错误', 'Unknown error');
  if (typeof e === 'string') return e;
  if (e instanceof Error) {
    return e.message && e.message.length > 0 ? e.message : String(e);
  }
  const errObj: ErrLike = e as ErrLike;
  if (errObj.message && errObj.message.length > 0) {
    return errObj.code !== undefined ? `[${errObj.code}] ${errObj.message}` : errObj.message;
  }
  if (errObj.code !== undefined) {
    return tr(`错误码 ${errObj.code}`, `Error ${errObj.code}`);
  }
  try {
    const js: string = JSON.stringify(e);
    if (js && js !== '{}') return js;
  } catch (_j) {
  }
  return String(e);
}

function copyFileSync(srcPath: string, dstPath: string): void {
  const slashIdx: number = dstPath.lastIndexOf('/');
  if (slashIdx > 0) {
    native.ensureDir(dstPath.substring(0, slashIdx));
  }
  const srcFile: fileIo.File = fileIo.openSync(srcPath, fileIo.OpenMode.READ_ONLY);
  const dstFile: fileIo.File = fileIo.openSync(
    dstPath,
    fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
  );
  const buf: ArrayBuffer = new ArrayBuffer(262144);
  try {
    let n: number = fileIo.readSync(srcFile.fd, buf);
    while (n > 0) {
      fileIo.writeSync(dstFile.fd, buf, { length: n });
      n = fileIo.readSync(srcFile.fd, buf);
    }
  } finally {
    try { fileIo.closeSync(dstFile); } catch (_e) {}
    try { fileIo.closeSync(srcFile); } catch (_e) {}
  }
}

function writeTextFileSync(dstPath: string, content: string): void {
  const slashIdx: number = dstPath.lastIndexOf('/');
  if (slashIdx > 0) {
    native.ensureDir(dstPath.substring(0, slashIdx));
  }
  const dstFile: fileIo.File = fileIo.openSync(
    dstPath,
    fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
  );
  try {
    fileIo.writeSync(dstFile.fd, content);
  } finally {
    try { fileIo.closeSync(dstFile); } catch (_e) {}
  }
}

class ImageManagerService {
  private activeReq: http.HttpRequest | undefined = undefined;
  private activeItemId: string = '';
  private cancelRequested: boolean = false;

  public isBusy(): boolean {
    return this.activeItemId.length > 0;
  }

  public getActiveItemId(): string {
    return this.activeItemId;
  }

  public cancelActiveDownload(): void {
    this.cancelRequested = true;
    if (this.activeReq) {
      try {
        this.activeReq.destroy();
      } catch (_e) {
      }
      this.activeReq = undefined;
    }
  }

  private isRedroid64ManagedReady(filesDir: string): boolean {
    const managedDir: string = `${filesDir}/images/redroid14`;
    const managedRootfs: string = `${managedDir}/rootfs`;
    // Note: never check system/bin/linker64 via accessSync — it is an absolute symlink
    // to /apex/com.android.runtime/bin/linker64 which dangles on the host filesystem.
    return pathExistsSync(`${managedRootfs}/system/build.prop`) &&
      pathExistsSync(`${managedRootfs}/system/bin/surfaceflinger`) &&
      pathExistsSync(`${managedDir}/.ready`);
  }

  private isRedroid64LegacyReady(filesDir: string): boolean {
    const legacySandbox: string = `${filesDir}/rootfs14`;
    return pathExistsSync(`${legacySandbox}/system/build.prop`) &&
      pathExistsSync(`${legacySandbox}/system/bin/surfaceflinger`);
  }

  private isRedroid3264ManagedReady(filesDir: string): boolean {
    const managedDir: string = `${filesDir}/images/redroid14_3264`;
    const managedRootfs: string = `${managedDir}/rootfs`;
    return pathExistsSync(`${managedRootfs}/system/build.prop`) &&
      pathExistsSync(`${managedRootfs}/system/bin/surfaceflinger`) &&
      pathExistsSync(`${managedRootfs}/system/bin/app_process32`) &&
      pathExistsSync(`${managedDir}/.ready`);
  }

  public isBaseImageInstalledSync(baseImageId: string, filesDir: string, androidDir: string): boolean {
    if (filesDir.length === 0) return false;
    if (baseImageId === 'redroid14_3264') {
      if (this.isRedroid3264ManagedReady(filesDir)) {
        return true;
      }
      if (androidDir.length > 0 && pathExistsSync(`${androidDir}/rootfs14_3264.tar.gz`)) {
        return true;
      }
      return false;
    }
    // Standard redroid14 (64-bit) — legacy 'aosp14_play' also resolves here.
    if (this.isRedroid64ManagedReady(filesDir)) {
      return true;
    }
    if (this.isRedroid64LegacyReady(filesDir)) {
      return true;
    }
    if (androidDir.length > 0 && pathExistsSync(`${androidDir}/rootfs14.tar`)) {
      return true;
    }
    return false;
  }

  public async probeItemStatus(itemId: string, filesDir: string, androidDir: string): Promise<ImageItemStatus> {
    if (itemId === 'redroid14') {
      const managedDir: string = `${filesDir}/images/redroid14`;
      const legacySandbox: string = `${filesDir}/rootfs14`;
      const archivePath: string = `${filesDir}/image_cache/redroid14_64only_layer0.tar.gz`;
      let installedPath: string = '';
      let canDelete: boolean = false;
      if (this.isRedroid64ManagedReady(filesDir)) {
        installedPath = managedDir;
        canDelete = true;
      } else if (this.isRedroid64LegacyReady(filesDir)) {
        installedPath = legacySandbox;
        canDelete = true;
      }
      const hasArchive: boolean = pathExistsSync(archivePath);
      const installedMb: number = installedPath.length > 0
        ? await native.getPathSizeMbAsync(installedPath)
        : 0;
      const archiveMb: number = hasArchive ? await native.getPathSizeMbAsync(archivePath) : 0;
      return {
        id: 'redroid14',
        installed: installedPath.length > 0,
        installedPath: installedPath,
        installedMb: installedMb,
        canDeleteInstalled: canDelete,
        hasArchive: hasArchive,
        archivePath: archivePath,
        archiveMb: archiveMb,
        supports32Bit: false,
      };
    }

    if (itemId === 'redroid14_3264') {
      const managedDir: string = `${filesDir}/images/redroid14_3264`;
      const archivePath: string = `${filesDir}/image_cache/redroid14_3264_layer0.tar.gz`;
      let installedPath: string = '';
      let canDelete: boolean = false;
      if (this.isRedroid3264ManagedReady(filesDir)) {
        installedPath = managedDir;
        canDelete = true;
      }
      const hasArchive: boolean = pathExistsSync(archivePath);
      const installedMb: number = installedPath.length > 0
        ? await native.getPathSizeMbAsync(installedPath)
        : 0;
      const archiveMb: number = hasArchive ? await native.getPathSizeMbAsync(archivePath) : 0;
      return {
        id: 'redroid14_3264',
        installed: installedPath.length > 0,
        installedPath: installedPath,
        installedMb: installedMb,
        canDeleteInstalled: canDelete,
        hasArchive: hasArchive,
        archivePath: archivePath,
        archiveMb: archiveMb,
        supports32Bit: true,
      };
    }

    if (itemId === 'aosp14_play') {
      const unpackDir: string = `${filesDir}/images/aosp14_play`;
      const archivePath: string = `${filesDir}/image_cache/aosp14_play_arm64-v8a-34_r14.zip`;
      const installed: boolean =
        pathExistsSync(`${unpackDir}/arm64-v8a/system.img`) ||
        pathExistsSync(`${unpackDir}/rootfs/system/build.prop`) ||
        pathExistsSync(`${unpackDir}/.ready`);
      const hasArchive: boolean = pathExistsSync(archivePath);
      const installedMb: number = installed ? await native.getPathSizeMbAsync(unpackDir) : 0;
      const archiveMb: number = hasArchive ? await native.getPathSizeMbAsync(archivePath) : 0;
      return {
        id: 'aosp14_play',
        installed: installed,
        installedPath: unpackDir,
        installedMb: installedMb,
        canDeleteInstalled: installed,
        hasArchive: hasArchive,
        archivePath: archivePath,
        archiveMb: archiveMb,
        supports32Bit: false,
      };
    }

    if (itemId === 'gms_full') {
      const sandboxLayer: string = `${filesDir}/gms_layer14`;
      const repoLayer: string = `${androidDir}/gms_layer14`;
      let installedPath: string = '';
      let canDelete: boolean = false;
      if (pathExistsSync(`${sandboxLayer}/system/priv-app/GmsCore/GmsCore.apk`)) {
        installedPath = sandboxLayer;
        canDelete = true;
      } else if (pathExistsSync(`${repoLayer}/system/priv-app/GmsCore/GmsCore.apk`)) {
        installedPath = repoLayer;
        canDelete = true;
      }
      const sandboxZip: string = `${filesDir}/image_cache/MindTheGapps-14.0.0-arm64.zip`;
      const repoZip: string = `${androidDir}/gms_cache/MindTheGapps-14.0.0-arm64.zip`;
      let archivePath: string = '';
      if (pathExistsSync(sandboxZip)) {
        archivePath = sandboxZip;
      } else if (pathExistsSync(repoZip)) {
        archivePath = repoZip;
      }
      const installedMb: number = installedPath.length > 0
        ? await native.getPathSizeMbAsync(installedPath)
        : 0;
      const archiveMb: number = archivePath.length > 0
        ? await native.getPathSizeMbAsync(archivePath)
        : 0;
      return {
        id: 'gms_full',
        installed: installedPath.length > 0,
        installedPath: installedPath,
        installedMb: installedMb,
        canDeleteInstalled: canDelete,
        hasArchive: archivePath.length > 0,
        archivePath: archivePath,
        archiveMb: archiveMb,
        supports32Bit: false,
      };
    }

    // gms_microg
    const microgSandbox: string = `${filesDir}/microg_layer14`;
    const microgRepo: string = `${androidDir}/microg_layer14`;
    let installedPath: string = '';
    if (pathExistsSync(`${microgSandbox}/system/priv-app/GmsCore/GmsCore.apk`)) {
      installedPath = microgSandbox;
    } else if (pathExistsSync(`${microgRepo}/system/priv-app/GmsCore/GmsCore.apk`)) {
      installedPath = microgRepo;
    }
    const cacheDir: string = `${filesDir}/image_cache/microg14`;
    const hasArchive: boolean = pathExistsSync(`${cacheDir}/${MICROG_APKS[0].fileName}`);
    const installedMb: number = installedPath.length > 0
      ? await native.getPathSizeMbAsync(installedPath)
      : 0;
    const archiveMb: number = hasArchive ? await native.getPathSizeMbAsync(cacheDir) : 0;
    return {
      id: 'gms_microg',
      installed: installedPath.length > 0,
      installedPath: installedPath,
      installedMb: installedMb,
      canDeleteInstalled: installedPath.length > 0,
      hasArchive: hasArchive,
      archivePath: cacheDir,
      archiveMb: archiveMb,
      supports32Bit: false,
    };
  }

  public async probeAll(filesDir: string, androidDir: string): Promise<ImageItemStatus[]> {
    const ids: string[] = ['redroid14', 'redroid14_3264', 'aosp14_play', 'gms_full', 'gms_microg'];
    const out: ImageItemStatus[] = [];
    for (let i: number = 0; i < ids.length; i++) {
      const st: ImageItemStatus = await this.probeItemStatus(ids[i], filesDir, androidDir);
      out.push(st);
    }
    return out;
  }

  private async httpGetJsonText(url: string, headers: Record<string, string>): Promise<string> {
    const req: http.HttpRequest = http.createHttp();
    this.activeReq = req;
    try {
      const resp: http.HttpResponse = await req.request(url, {
        method: http.RequestMethod.GET,
        header: headers,
        expectDataType: http.HttpDataType.STRING,
        usingCache: false,
        usingProxy: true,
        connectTimeout: 30000,
        readTimeout: 30000,
      });
      if (this.cancelRequested) {
        throw new Error('CANCELLED');
      }
      if (resp.responseCode < 200 || resp.responseCode >= 300) {
        throw new Error(tr(`服务器返回异常 (HTTP ${resp.responseCode})`, `Server returned HTTP ${resp.responseCode}`));
      }
      return typeof resp.result === 'string' ? resp.result : String(resp.result);
    } finally {
      try { req.destroy(); } catch (_e) {}
      if (this.activeReq === req) {
        this.activeReq = undefined;
      }
    }
  }

  private async downloadFileStreaming(
    url: string,
    destPath: string,
    estBytes: number,
    onChunkProgress: (receivedBytes: number, totalBytes: number) => void,
    headers?: Record<string, string>
  ): Promise<void> {
    const slashIdx: number = destPath.lastIndexOf('/');
    if (slashIdx > 0) {
      native.ensureDir(destPath.substring(0, slashIdx));
    }
    const partPath: string = `${destPath}.part`;
    try {
      if (pathExistsSync(partPath)) {
        fileIo.unlinkSync(partPath);
      }
    } catch (_e) {
    }

    const outFile: fileIo.File = fileIo.openSync(
      partPath,
      fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
    );
    const req: http.HttpRequest = http.createHttp();
    this.activeReq = req;
    let received: number = 0;
    let total: number = estBytes;
    let writeErr: string = '';
    let lastEmitMs: number = 0;

    req.on('dataReceive', (chunk: ArrayBuffer) => {
      if (this.cancelRequested || writeErr.length > 0) return;
      if (chunk.byteLength <= 0) return;
      try {
        fileIo.writeSync(outFile.fd, chunk);
        received += chunk.byteLength;
        const now: number = Date.now();
        if (now - lastEmitMs >= 140) {
          lastEmitMs = now;
          onChunkProgress(received, total > received ? total : received);
        }
      } catch (e) {
        writeErr = tr(`写入文件失败：${formatErrorMsg(e)}`, `Failed to write file: ${formatErrorMsg(e)}`);
      }
    });

    req.on('dataReceiveProgress', (info: http.DataReceiveProgressInfo) => {
      if (this.cancelRequested) return;
      if (info.totalSize > 0) {
        total = info.totalSize;
      }
      const cur: number = info.receiveSize > received ? info.receiveSize : received;
      const now: number = Date.now();
      if (now - lastEmitMs >= 140) {
        lastEmitMs = now;
        onChunkProgress(cur, total > cur ? total : cur);
      }
    });

    let httpCode: number = 0;
    try {
      const reqOpts: http.HttpRequestOptions = {
        method: http.RequestMethod.GET,
        usingCache: false,
        usingProxy: true,
        connectTimeout: 30000,
        readTimeout: 0,
      };
      if (headers) {
        reqOpts.header = headers;
      }
      httpCode = await req.requestInStream(url, reqOpts);
    } finally {
      try { req.off('dataReceive'); } catch (_e) {}
      try { req.off('dataReceiveProgress'); } catch (_e) {}
      try { req.destroy(); } catch (_e) {}
      if (this.activeReq === req) {
        this.activeReq = undefined;
      }
      try { fileIo.closeSync(outFile); } catch (_e) {}
    }

    if (this.cancelRequested) {
      try { fileIo.unlinkSync(partPath); } catch (_e) {}
      throw new Error('CANCELLED');
    }
    if (writeErr.length > 0) {
      try { fileIo.unlinkSync(partPath); } catch (_e) {}
      throw new Error(writeErr);
    }
    if (httpCode < 200 || httpCode >= 300) {
      try { fileIo.unlinkSync(partPath); } catch (_e) {}
      throw new Error(tr(`服务器返回异常 (HTTP ${httpCode})`, `Server returned HTTP ${httpCode}`));
    }
    if (received <= 0) {
      try { fileIo.unlinkSync(partPath); } catch (_e) {}
      throw new Error(tr('下载内容为空，请重试', 'Downloaded content is empty, please retry'));
    }
    onChunkProgress(received, total > received ? total : received);
    try {
      if (pathExistsSync(destPath)) {
        fileIo.unlinkSync(destPath);
      }
    } catch (_e) {
    }
    fileIo.renameSync(partPath, destPath);
  }

  private async downloadRedroidOciImage(
    itemId: string,
    repo: string,
    tag: string,
    estBytes: number,
    archiveName: string,
    label: string,
    filesDir: string,
    localTarGzPath: string,
    keepArchive: boolean,
    onProgress: (p: ImageDownloadProgress) => void
  ): Promise<string> {
    const archivePath: string = `${filesDir}/image_cache/${archiveName}`;
    const outDir: string = `${filesDir}/images/${itemId}`;
    const rootfsDir: string = `${outDir}/rootfs`;
    let totalBytes: number = estBytes;
    let srcArchivePath: string = archivePath;
    let usingExternalSeed: boolean = false;

    if (localTarGzPath.length > 0 && pathExistsSync(localTarGzPath) &&
        fileSizeSync(localTarGzPath) >= 10 * 1024 * 1024) {
      srcArchivePath = localTarGzPath;
      usingExternalSeed = true;
      totalBytes = fileSizeSync(localTarGzPath);
    } else if (!pathExistsSync(archivePath) || fileSizeSync(archivePath) < 10 * 1024 * 1024) {
      let downloadedOk: boolean = false;
      let lastMirrorErr: string = '';

      for (let mIdx: number = 0; mIdx < OCI_MIRRORS.length; mIdx++) {
        if (this.cancelRequested) {
          return 'CANCELLED';
        }
        const ep: OciMirrorEndpoint = OCI_MIRRORS[mIdx];
        const epName: string = tr(ep.nameZh, ep.nameEn);
        try {
          onProgress({
            itemId: itemId,
            phase: 'downloading',
            percent: 0,
            receivedMb: 0,
            totalMb: estBytes / (1024 * 1024),
            detail: tr(
              `正在连接${epName}获取 ${label} 固件信息...`,
              `Connecting to ${epName} for ${label} info...`
            ),
          });
          const tokUrl: string =
            `${ep.authUrl}?service=${ep.service}&scope=repository:${repo}:pull`;
          const tokJson: string = await this.httpGetJsonText(tokUrl, {});
          const tokParsed: DockerTokenResp = JSON.parse(tokJson) as DockerTokenResp;
          const token: string = tokParsed.token ?? tokParsed.access_token ?? '';
          if (token.length === 0) {
            throw new Error(tr('获取下载授权失败', 'Failed to obtain download token'));
          }

          const indexUrl: string = `${ep.registry}/v2/${repo}/manifests/${tag}`;
          const indexJson: string = await this.httpGetJsonText(indexUrl, {
            'Authorization': `Bearer ${token}`,
            'Accept': 'application/vnd.docker.distribution.manifest.list.v2+json, application/vnd.oci.image.index.v1+json, application/vnd.docker.distribution.manifest.v2+json',
          });
          const indexParsed: DockerManifestResp = JSON.parse(indexJson) as DockerManifestResp;
          let layers: DockerLayerEntry[] = indexParsed.layers ?? [];

          if (layers.length === 0 && indexParsed.manifests && indexParsed.manifests.length > 0) {
            let arm64Digest: string = '';
            for (let i: number = 0; i < indexParsed.manifests.length; i++) {
              const m: DockerManifestEntry = indexParsed.manifests[i];
              if (m.platform && m.platform.architecture === 'arm64' && m.digest) {
                arm64Digest = m.digest;
                break;
              }
            }
            if (arm64Digest.length === 0) {
              throw new Error(tr('未找到适配本机的 ARM64 固件版本', 'No compatible ARM64 firmware found'));
            }
            const mUrl: string = `${ep.registry}/v2/${repo}/manifests/${arm64Digest}`;
            const mJson: string = await this.httpGetJsonText(mUrl, {
              'Authorization': `Bearer ${token}`,
              'Accept': 'application/vnd.docker.distribution.manifest.v2+json, application/vnd.oci.image.manifest.v1+json',
            });
            const mParsed: DockerManifestResp = JSON.parse(mJson) as DockerManifestResp;
            layers = mParsed.layers ?? [];
          }
          if (layers.length === 0 || !layers[0].digest) {
            throw new Error(tr('固件文件列表为空', 'Firmware file list is empty'));
          }

          let sumSize: number = 0;
          for (let i: number = 0; i < layers.length; i++) {
            sumSize += layers[i].size ?? 0;
          }
          if (sumSize > 0) {
            totalBytes = sumSize;
          }

          let doneBytes: number = 0;
          for (let i: number = 0; i < layers.length; i++) {
            const layer: DockerLayerEntry = layers[i];
            const digest: string = layer.digest ?? '';
            const layerSize: number = layer.size ?? estBytes;
            const dst: string = i === 0 ? archivePath : `${filesDir}/image_cache/${itemId}_layer${i}.tar.gz`;
            const blobUrl: string = `${ep.registry}/v2/${repo}/blobs/${digest}`;
            await this.downloadFileStreaming(
              blobUrl,
              dst,
              layerSize,
              (rec: number, _tot: number) => {
                const cur: number = doneBytes + rec;
                const tot: number = totalBytes > cur ? totalBytes : cur;
                const pct: number = tot > 0 ? Math.min(95, Math.round((cur * 95) / tot)) : 0;
                onProgress({
                  itemId: itemId,
                  phase: 'downloading',
                  percent: pct,
                  receivedMb: cur / (1024 * 1024),
                  totalMb: tot / (1024 * 1024),
                  detail: tr(
                    `正在下载 ${label}（${epName}）${pct}%`,
                    `Downloading ${label} (${epName}) ${pct}%`
                  ),
                });
              },
              { 'Authorization': `Bearer ${token}` }
            );
            doneBytes += layerSize;
          }
          downloadedOk = true;
          break;
        } catch (err) {
          const msg: string = formatErrorMsg(err);
          if (this.cancelRequested || msg === 'CANCELLED') {
            return 'CANCELLED';
          }
          lastMirrorErr = `${epName}: ${msg}`;
        }
      }

      if (!downloadedOk) {
        return `ERR:${tr(
          `所有下载节点均连接失败（${lastMirrorErr}），请检查网络或使用本地导入`,
          `All download mirrors failed (${lastMirrorErr}). Please check your network or import locally.`
        )}`;
      }
    }

    onProgress({
      itemId: itemId,
      phase: 'extracting',
      percent: 96,
      receivedMb: totalBytes / (1024 * 1024),
      totalMb: totalBytes / (1024 * 1024),
      detail: tr(`正在解压安装 ${label}，请稍候...`, `Extracting and installing ${label}, please wait...`),
    });
    await native.deleteManagedPathAsync(outDir);
    native.ensureDir(rootfsDir);

    const extRes: string = await native.extractTarGzAsync(srcArchivePath, rootfsDir);
    if (!extRes.startsWith('OK')) {
      return extRes;
    }
    // Extract any secondary layers if present
    if (!usingExternalSeed) {
      for (let i: number = 1; i < 8; i++) {
        const extraLayer: string = `${filesDir}/image_cache/${itemId}_layer${i}.tar.gz`;
        if (!pathExistsSync(extraLayer)) break;
        const r2: string = await native.extractTarGzAsync(extraLayer, rootfsDir);
        if (!r2.startsWith('OK')) {
          return r2;
        }
        if (!keepArchive) {
          await native.deleteManagedPathAsync(extraLayer);
        }
      }
    }

    writeTextFileSync(`${outDir}/.ready`, `image=${repo}:${tag}\n`);
    if (!keepArchive && !usingExternalSeed) {
      await native.deleteManagedPathAsync(archivePath);
    }

    onProgress({
      itemId: itemId,
      phase: 'done',
      percent: 100,
      receivedMb: totalBytes / (1024 * 1024),
      totalMb: totalBytes / (1024 * 1024),
      detail: usingExternalSeed
        ? tr(`${label} 已完成本地导入安装`, `${label} imported and installed`)
        : (keepArchive
          ? tr(`${label} 已安装就绪（已保留安装包）`, `${label} installed (archive kept)`)
          : tr(`${label} 已安装就绪`, `${label} installed and ready`)),
    });
    return 'OK';
  }

  public isGmsOnlineDownloadEnabled(): boolean {
    return GMS_ONLINE_DOWNLOAD_ENABLED;
  }

  public async importLocalFirmware(
    itemId: string,
    srcUri: string,
    filesDir: string,
    onProgress: (p: ImageDownloadProgress) => void
  ): Promise<string> {
    if (this.activeItemId.length > 0) {
      return `ERR:${tr('已有正在进行的下载或导入任务，请稍候', 'Another download or import task is already running')}`;
    }
    if (itemId !== 'redroid14' && itemId !== 'redroid14_3264' &&
        itemId !== 'gms_full' && itemId !== 'gms_microg') {
      return `ERR:${tr('不支持该类型的本地导入', 'Local import is not supported for this package')}`;
    }
    this.activeItemId = itemId;
    this.cancelRequested = false;

    const lowerUri: string = srcUri.toLowerCase();
    const isZipUri: boolean = lowerUri.endsWith('.zip');
    const isApkUri: boolean = lowerUri.endsWith('.apk');

    // Local import for Full GMS (MindTheGapps 14 .zip or pre-assembled gms_layer14 .tar/.tar.gz)
    if (itemId === 'gms_full') {
      const tmpArchive: string = `${filesDir}/image_cache/_import_gms_full_${Date.now()}${isZipUri ? '.zip' : '.tar.gz'}`;
      const stageDir: string = `${filesDir}/image_cache/gms_stage_tmp`;
      const outDir: string = `${filesDir}/gms_layer14`;
      try {
        native.ensureDir(`${filesDir}/image_cache`);
        onProgress({
          itemId: itemId,
          phase: 'downloading',
          percent: 15,
          receivedMb: 0,
          totalMb: 0,
          detail: tr('正在读取本地 GMS 扩展包...', 'Reading local GMS package...'),
        });
        copyFileSync(srcUri, tmpArchive);
        const szMb: number = fileSizeSync(tmpArchive) / (1024 * 1024);
        if (szMb < 5) {
          try { fileIo.unlinkSync(tmpArchive); } catch (_e) {}
          return `ERR:${tr('所选文件体积过小，请选择有效的 MindTheGapps 14 (.zip) 或 gms_layer14 (.tar.gz) 扩展包', 'Selected file is too small. Choose a valid MindTheGapps 14 (.zip) or gms_layer14 (.tar.gz) package.')}`;
        }
        onProgress({
          itemId: itemId,
          phase: 'extracting',
          percent: 55,
          receivedMb: szMb,
          totalMb: szMb,
          detail: tr(`正在解压并配置完整 GMS（${szMb.toFixed(0)} MB）...`, `Extracting and configuring Full GMS (${szMb.toFixed(0)} MB)...`),
        });
        await native.deleteManagedPathAsync(stageDir);
        native.ensureDir(stageDir);
        const extRes: string = isZipUri
          ? await native.extractZip64Async(tmpArchive, stageDir)
          : await native.extractTarGzAsync(tmpArchive, stageDir);
        try { fileIo.unlinkSync(tmpArchive); } catch (_e2) {}
        if (!extRes.startsWith('OK')) {
          await native.deleteManagedPathAsync(stageDir);
          return extRes;
        }
        onProgress({
          itemId: itemId,
          phase: 'extracting',
          percent: 85,
          receivedMb: szMb,
          totalMb: szMb,
          detail: tr('正在校验并组装 Google 服务层...', 'Verifying and assembling Google Services layer...'),
        });
        // Support both raw MindTheGapps zips (system/product/priv-app/GmsCore) and pre-assembled gms_layer14 tarballs
        let asmOk: boolean = false;
        const asmRes: string = await native.assembleGmsLayerAsync(stageDir, outDir);
        if (asmRes.startsWith('OK') && pathExistsSync(`${outDir}/system/priv-app/GmsCore/GmsCore.apk`)) {
          asmOk = true;
        } else if (pathExistsSync(`${stageDir}/gms_layer14/system/priv-app/GmsCore/GmsCore.apk`)) {
          const asmNested: string = await native.assembleGmsLayerAsync(`${stageDir}/gms_layer14`, outDir);
          asmOk = asmNested.startsWith('OK') && pathExistsSync(`${outDir}/system/priv-app/GmsCore/GmsCore.apk`);
        }
        await native.deleteManagedPathAsync(stageDir);
        if (!asmOk) {
          return `ERR:${tr('未在包内检测到有效的 GmsCore.apk（请确认是 Android 14 arm64 MindTheGapps 扩展包）', 'Valid GmsCore.apk not found in archive (use Android 14 arm64 MindTheGapps package).')}`;
        }
        onProgress({
          itemId: itemId,
          phase: 'done',
          percent: 100,
          receivedMb: szMb,
          totalMb: szMb,
          detail: tr('完整 GMS 本地导入完成', 'Full GMS local import completed'),
        });
        return 'OK';
      } catch (e) {
        try { fileIo.unlinkSync(tmpArchive); } catch (_e3) {}
        await native.deleteManagedPathAsync(stageDir);
        return `ERR:${tr(`本地导入失败：${formatErrorMsg(e)}`, `Local import failed: ${formatErrorMsg(e)}`)}`;
      } finally {
        this.activeItemId = '';
      }
    }

    // Local import for microG (.apk directly, or .zip / .tar.gz containing GmsCore.apk / microg_layer14)
    if (itemId === 'gms_microg') {
      const tmpExt: string = isApkUri ? '.apk' : (isZipUri ? '.zip' : '.tar.gz');
      const tmpArchive: string = `${filesDir}/image_cache/_import_microg_${Date.now()}${tmpExt}`;
      const stageDir: string = `${filesDir}/image_cache/microg_stage_tmp`;
      const outDir: string = `${filesDir}/microg_layer14`;
      try {
        native.ensureDir(`${filesDir}/image_cache`);
        onProgress({
          itemId: itemId,
          phase: 'downloading',
          percent: 20,
          receivedMb: 0,
          totalMb: 0,
          detail: tr('正在读取本地 microG 安装包...', 'Reading local microG package...'),
        });
        copyFileSync(srcUri, tmpArchive);
        const szMb: number = fileSizeSync(tmpArchive) / (1024 * 1024);
        if (szMb < 1) {
          try { fileIo.unlinkSync(tmpArchive); } catch (_e) {}
          return `ERR:${tr('所选文件体积过小，不是有效的 microG 扩展包', 'Selected file is too small to be a valid microG package')}`;
        }
        onProgress({
          itemId: itemId,
          phase: 'extracting',
          percent: 65,
          receivedMb: szMb,
          totalMb: szMb,
          detail: tr(`正在配置 microG 扩展层（${szMb.toFixed(1)} MB）...`, `Configuring microG layer (${szMb.toFixed(1)} MB)...`),
        });
        if (isApkUri) {
          await native.deleteManagedPathAsync(outDir);
          copyFileSync(tmpArchive, `${outDir}/system/priv-app/GmsCore/GmsCore.apk`);
          try { fileIo.unlinkSync(tmpArchive); } catch (_e2) {}
          writeTextFileSync(`${outDir}/system/etc/permissions/privapp-permissions-microg.xml`, MICROG_PRIVAPP_XML);
          writeTextFileSync(`${outDir}/.microg_ready`, `imported_apk=${Date.now()}\n`);
        } else {
          await native.deleteManagedPathAsync(stageDir);
          native.ensureDir(stageDir);
          const extRes: string = isZipUri
            ? await native.extractZip64Async(tmpArchive, stageDir)
            : await native.extractTarGzAsync(tmpArchive, stageDir);
          try { fileIo.unlinkSync(tmpArchive); } catch (_e2) {}
          if (!extRes.startsWith('OK')) {
            await native.deleteManagedPathAsync(stageDir);
            return extRes;
          }
          await native.deleteManagedPathAsync(outDir);
          let foundCore: boolean = false;
          const coreCandidates: string[] = [
            `${stageDir}/system/priv-app/GmsCore/GmsCore.apk`,
            `${stageDir}/microg_layer14/system/priv-app/GmsCore/GmsCore.apk`,
            `${stageDir}/GmsCore.apk`,
          ];
          for (let ci: number = 0; ci < coreCandidates.length; ci++) {
            if (pathExistsSync(coreCandidates[ci])) {
              copyFileSync(coreCandidates[ci], `${outDir}/system/priv-app/GmsCore/GmsCore.apk`);
              foundCore = true;
              break;
            }
          }
          const storeCandidates: string[] = [
            `${stageDir}/system/priv-app/Phonesky/Phonesky.apk`,
            `${stageDir}/microg_layer14/system/priv-app/Phonesky/Phonesky.apk`,
            `${stageDir}/Phonesky.apk`,
            `${stageDir}/FakeStore.apk`,
          ];
          for (let si: number = 0; si < storeCandidates.length; si++) {
            if (pathExistsSync(storeCandidates[si])) {
              copyFileSync(storeCandidates[si], `${outDir}/system/priv-app/Phonesky/Phonesky.apk`);
              break;
            }
          }
          const gsfCandidates: string[] = [
            `${stageDir}/system/priv-app/GsfProxy/GsfProxy.apk`,
            `${stageDir}/microg_layer14/system/priv-app/GsfProxy/GsfProxy.apk`,
            `${stageDir}/GsfProxy.apk`,
          ];
          for (let gi: number = 0; gi < gsfCandidates.length; gi++) {
            if (pathExistsSync(gsfCandidates[gi])) {
              copyFileSync(gsfCandidates[gi], `${outDir}/system/priv-app/GsfProxy/GsfProxy.apk`);
              break;
            }
          }
          await native.deleteManagedPathAsync(stageDir);
          if (!foundCore) {
            return `ERR:${tr('未在压缩包内找到 GmsCore.apk，请确认 microG 包格式正确', 'GmsCore.apk not found in archive. Verify the microG package.')}`;
          }
          writeTextFileSync(`${outDir}/system/etc/permissions/privapp-permissions-microg.xml`, MICROG_PRIVAPP_XML);
          writeTextFileSync(`${outDir}/.microg_ready`, `imported_archive=${Date.now()}\n`);
        }
        onProgress({
          itemId: itemId,
          phase: 'done',
          percent: 100,
          receivedMb: szMb,
          totalMb: szMb,
          detail: tr('microG 本地导入完成', 'microG local import completed'),
        });
        return 'OK';
      } catch (e) {
        try { fileIo.unlinkSync(tmpArchive); } catch (_e3) {}
        await native.deleteManagedPathAsync(stageDir);
        return `ERR:${tr(`本地导入失败：${formatErrorMsg(e)}`, `Local import failed: ${formatErrorMsg(e)}`)}`;
      } finally {
        this.activeItemId = '';
      }
    }

    const label: string = itemId === 'redroid14_3264'
      ? tr('Android 14 兼容版（32/64 位）', 'Android 14 Compatible (32/64-bit)')
      : tr('Android 14 标准版（64 位）', 'Android 14 Standard (64-bit)');
    const tmpArchive: string = `${filesDir}/image_cache/_import_${itemId}_${Date.now()}.tar.gz`;
    const outDir: string = `${filesDir}/images/${itemId}`;
    const rootfsDir: string = `${outDir}/rootfs`;
    try {
      native.ensureDir(`${filesDir}/image_cache`);
      onProgress({
        itemId: itemId,
        phase: 'downloading',
        percent: 10,
        receivedMb: 0,
        totalMb: 0,
        detail: tr(`正在读取本地固件包（${label}）...`, `Reading local firmware package (${label})...`),
      });
      copyFileSync(srcUri, tmpArchive);
      const szMb: number = fileSizeSync(tmpArchive) / (1024 * 1024);
      if (szMb < 10) {
        try { fileIo.unlinkSync(tmpArchive); } catch (_e) {}
        return `ERR:${tr('所选文件体积过小，不是有效的 Android 系统固件包', 'Selected file is too small to be a valid Android firmware package')}`;
      }
      onProgress({
        itemId: itemId,
        phase: 'extracting',
        percent: 55,
        receivedMb: szMb,
        totalMb: szMb,
        detail: tr(`正在解压安装 ${label}（${szMb.toFixed(0)} MB）...`, `Extracting and installing ${label} (${szMb.toFixed(0)} MB)...`),
      });
      await native.deleteManagedPathAsync(outDir);
      native.ensureDir(rootfsDir);
      const extRes: string = await native.extractTarGzAsync(tmpArchive, rootfsDir);
      try { fileIo.unlinkSync(tmpArchive); } catch (_e) {}
      if (!extRes.startsWith('OK')) {
        return extRes;
      }
      if (!pathExistsSync(`${rootfsDir}/system/build.prop`)) {
        await native.deleteManagedPathAsync(outDir);
        return `ERR:${tr('解压后未检测到有效 Android 系统文件，请确认固件包格式正确', 'No valid Android system files found after extraction. Please verify the package.')}`;
      }
      if (itemId === 'redroid14_3264' && !pathExistsSync(`${rootfsDir}/system/bin/app_process32`)) {
        await native.deleteManagedPathAsync(outDir);
        return `ERR:${tr('所选固件包不包含 32 位运行组件，请选择标准版导入或使用 32/64 位固件包', 'This package does not include 32-bit components. Import it as Standard (64-bit) or use a 32/64-bit package.')}`;
      }
      writeTextFileSync(`${outDir}/.ready`, `imported=${Date.now()}\n`);
      onProgress({
        itemId: itemId,
        phase: 'done',
        percent: 100,
        receivedMb: szMb,
        totalMb: szMb,
        detail: tr(`${label} 本地导入完成`, `${label} local import completed`),
      });
      return 'OK';
    } catch (e) {
      try { fileIo.unlinkSync(tmpArchive); } catch (_e2) {}
      return `ERR:${tr(`本地导入失败：${formatErrorMsg(e)}`, `Local import failed: ${formatErrorMsg(e)}`)}`;
    } finally {
      this.activeItemId = '';
    }
  }

  public async downloadAndInstall(
    itemId: string,
    filesDir: string,
    androidDir: string,
    keepArchive: boolean,
    onProgress: (p: ImageDownloadProgress) => void
  ): Promise<string> {
    if (this.activeItemId.length > 0) {
      return `ERR:${tr('已有正在进行的下载任务，请稍候或先取消', 'A download task is already in progress. Please wait or cancel it first.')}`;
    }
    this.activeItemId = itemId;
    this.cancelRequested = false;

    try {
      if (itemId === 'redroid14') {
        return await this.downloadRedroidOciImage(
          'redroid14',
          REDROID14_64_REPO,
          REDROID14_64_TAG,
          REDROID14_64_EST_BYTES,
          'redroid14_64only_layer0.tar.gz',
          tr('Android 14 标准版（64 位）', 'Android 14 Standard (64-bit)'),
          filesDir,
          '',
          keepArchive,
          onProgress
        );
      }

      if (itemId === 'redroid14_3264') {
        return await this.downloadRedroidOciImage(
          'redroid14_3264',
          REDROID14_3264_REPO,
          REDROID14_3264_TAG,
          REDROID14_3264_EST_BYTES,
          'redroid14_3264_layer0.tar.gz',
          tr('Android 14 兼容版（32/64 位）', 'Android 14 Compatible (32/64-bit)'),
          filesDir,
          `${androidDir}/rootfs14_3264.tar.gz`,
          keepArchive,
          onProgress
        );
      }

      if (itemId === 'aosp14_play') {
        const archivePath: string = `${filesDir}/image_cache/aosp14_play_arm64-v8a-34_r14.zip`;
        const outDir: string = `${filesDir}/images/aosp14_play`;

        if (!pathExistsSync(archivePath) || fileSizeSync(archivePath) < 100 * 1024 * 1024) {
          onProgress({
            itemId: itemId,
            phase: 'downloading',
            percent: 0,
            receivedMb: 0,
            totalMb: AOSP14_PLAY_EST_BYTES / (1024 * 1024),
            detail: tr('正在连接 Google 官方固件服务器...', 'Connecting to Google official firmware server...'),
          });
          await this.downloadFileStreaming(
            AOSP14_PLAY_URL,
            archivePath,
            AOSP14_PLAY_EST_BYTES,
            (rec: number, tot: number) => {
              const pct: number = tot > 0 ? Math.min(95, Math.round((rec * 95) / tot)) : 0;
              onProgress({
                itemId: itemId,
                phase: 'downloading',
                percent: pct,
                receivedMb: rec / (1024 * 1024),
                totalMb: tot / (1024 * 1024),
                detail: tr(`正在下载 Google 官方固件 ${pct}%`, `Downloading Google official firmware ${pct}%`),
              });
            }
          );
        }

        onProgress({
          itemId: itemId,
          phase: 'extracting',
          percent: 97,
          receivedMb: AOSP14_PLAY_EST_BYTES / (1024 * 1024),
          totalMb: AOSP14_PLAY_EST_BYTES / (1024 * 1024),
          detail: tr('正在高速解压官方固件（约 3 GB，请稍候）...', 'Extracting official firmware (~3 GB, please wait)...'),
        });
        await native.deleteManagedPathAsync(outDir);
        native.ensureDir(outDir);
        const zipRes: string = await native.extractZip64Async(archivePath, outDir);
        if (!zipRes.startsWith('OK')) {
          return zipRes;
        }
        writeTextFileSync(`${outDir}/.ready`, `url=${AOSP14_PLAY_URL}\n`);

        if (!keepArchive) {
          await native.deleteManagedPathAsync(archivePath);
        }
        onProgress({
          itemId: itemId,
          phase: 'done',
          percent: 100,
          receivedMb: AOSP14_PLAY_EST_BYTES / (1024 * 1024),
          totalMb: AOSP14_PLAY_EST_BYTES / (1024 * 1024),
          detail: keepArchive
            ? tr('下载与解压完成（已保留安装包）', 'Download and extraction complete (archive kept)')
            : tr('下载与解压完成（已自动清理安装包）', 'Download and extraction complete (archive cleaned)'),
        });
        return 'OK';
      }

      if (itemId === 'gms_full') {
        const sandboxZip: string = `${filesDir}/image_cache/MindTheGapps-14.0.0-arm64.zip`;
        const repoZip: string = `${androidDir}/gms_cache/MindTheGapps-14.0.0-arm64.zip`;
        let useZip: string = sandboxZip;
        let reusedRepoZip: boolean = false;

        if (!pathExistsSync(sandboxZip)) {
          if (pathExistsSync(repoZip)) {
            onProgress({
              itemId: itemId,
              phase: 'extracting',
              percent: 25,
              receivedMb: 0,
              totalMb: MINDTHEGAPPS14_EST_BYTES / (1024 * 1024),
              detail: tr('检测到本地安装包，正在准备安装...', 'Found local package, preparing to install...'),
            });
            useZip = repoZip;
            reusedRepoZip = true;
          } else {
            onProgress({
              itemId: itemId,
              phase: 'downloading',
              percent: 0,
              receivedMb: 0,
              totalMb: MINDTHEGAPPS14_EST_BYTES / (1024 * 1024),
              detail: tr('正在下载 Google 服务组件包...', 'Downloading Google Services package...'),
            });
            await this.downloadFileStreaming(
              MINDTHEGAPPS14_URL,
              sandboxZip,
              MINDTHEGAPPS14_EST_BYTES,
              (rec: number, tot: number) => {
                const pct: number = tot > 0 ? Math.min(95, Math.round((rec * 95) / tot)) : 0;
                onProgress({
                  itemId: itemId,
                  phase: 'downloading',
                  percent: pct,
                  receivedMb: rec / (1024 * 1024),
                  totalMb: tot / (1024 * 1024),
                  detail: tr(`正在下载 Google 服务组件 ${pct}%`, `Downloading Google Services ${pct}%`),
                });
              }
            );
          }
        }

        const stageDir: string = `${filesDir}/image_cache/gms_stage_tmp`;
        const outDir: string = `${filesDir}/gms_layer14`;
        onProgress({
          itemId: itemId,
          phase: 'extracting',
          percent: 96,
          receivedMb: MINDTHEGAPPS14_EST_BYTES / (1024 * 1024),
          totalMb: MINDTHEGAPPS14_EST_BYTES / (1024 * 1024),
          detail: tr('正在安装并配置 Google 服务扩展组件...', 'Installing and configuring Google Services components...'),
        });
        await native.deleteManagedPathAsync(stageDir);
        native.ensureDir(stageDir);
        const zipRes: string = await native.extractZip64Async(useZip, stageDir);
        if (!zipRes.startsWith('OK')) {
          return zipRes;
        }
        const asmRes: string = await native.assembleGmsLayerAsync(stageDir, outDir);
        if (!asmRes.startsWith('OK')) {
          return asmRes;
        }
        if (!keepArchive && !reusedRepoZip) {
          await native.deleteManagedPathAsync(sandboxZip);
        }
        onProgress({
          itemId: itemId,
          phase: 'done',
          percent: 100,
          receivedMb: MINDTHEGAPPS14_EST_BYTES / (1024 * 1024),
          totalMb: MINDTHEGAPPS14_EST_BYTES / (1024 * 1024),
          detail: keepArchive
            ? tr('Google 服务组件已安装就绪（已保留安装包）', 'Google Services installed (archive kept)')
            : tr('Google 服务组件已安装就绪（已清理安装包）', 'Google Services installed (archive cleaned)'),
        });
        return 'OK';
      }

      if (itemId === 'gms_microg') {
        const cacheDir: string = `${filesDir}/image_cache/microg14`;
        const outDir: string = `${filesDir}/microg_layer14`;
        native.ensureDir(cacheDir);
        let totalEst: number = 0;
        for (let i: number = 0; i < MICROG_APKS.length; i++) {
          totalEst += MICROG_APKS[i].estBytes;
        }
        let completedBytes: number = 0;

        for (let i: number = 0; i < MICROG_APKS.length; i++) {
          const item: MicrogApkEntry = MICROG_APKS[i];
          const cachedApk: string = `${cacheDir}/${item.fileName}`;
          if (!pathExistsSync(cachedApk)) {
            await this.downloadFileStreaming(
              item.url,
              cachedApk,
              item.estBytes,
              (rec: number, _tot: number) => {
                const overallRec: number = completedBytes + rec;
                const overallTot: number = totalEst > overallRec ? totalEst : overallRec;
                const pct: number = overallTot > 0 ? Math.min(95, Math.round((overallRec * 95) / overallTot)) : 0;
                onProgress({
                  itemId: itemId,
                  phase: 'downloading',
                  percent: pct,
                  receivedMb: overallRec / (1024 * 1024),
                  totalMb: overallTot / (1024 * 1024),
                  detail: tr(
                    `正在下载 microG (${i + 1}/${MICROG_APKS.length}) ${pct}%`,
                    `Downloading microG (${i + 1}/${MICROG_APKS.length}) ${pct}%`
                  ),
                });
              }
            );
          }
          completedBytes += item.estBytes;
        }

        onProgress({
          itemId: itemId,
          phase: 'extracting',
          percent: 98,
          receivedMb: totalEst / (1024 * 1024),
          totalMb: totalEst / (1024 * 1024),
          detail: tr('正在安装轻量 microG 服务组件...', 'Installing lightweight microG components...'),
        });
        await native.deleteManagedPathAsync(outDir);
        for (let i: number = 0; i < MICROG_APKS.length; i++) {
          const item: MicrogApkEntry = MICROG_APKS[i];
          copyFileSync(`${cacheDir}/${item.fileName}`, `${outDir}/${item.destRel}`);
        }
        writeTextFileSync(`${outDir}/system/etc/permissions/privapp-permissions-microg.xml`, MICROG_PRIVAPP_XML);
        writeTextFileSync(`${outDir}/.microg_ready`, 'version=0.3.18.252432\n');

        if (!keepArchive) {
          await native.deleteManagedPathAsync(cacheDir);
        }
        onProgress({
          itemId: itemId,
          phase: 'done',
          percent: 100,
          receivedMb: totalEst / (1024 * 1024),
          totalMb: totalEst / (1024 * 1024),
          detail: keepArchive
            ? tr('microG 服务组件已安装就绪（已保留安装包）', 'microG installed (archive kept)')
            : tr('microG 服务组件已安装就绪（已清理安装包）', 'microG installed (archive cleaned)'),
        });
        return 'OK';
      }

      return `ERR:${tr('不支持的固件类型', 'Unsupported firmware type')}`;
    } catch (e) {
      const msg: string = formatErrorMsg(e);
      if (msg.indexOf('CANCELLED') >= 0 || this.cancelRequested) {
        onProgress({
          itemId: itemId,
          phase: 'cancelled',
          percent: 0,
          receivedMb: 0,
          totalMb: 0,
          detail: tr('已取消下载', 'Download cancelled'),
        });
        return 'CANCELLED';
      }
      const isGmsItem: boolean = itemId === 'gms_full' || itemId === 'gms_microg';
      const friendlyMsg: string = isGmsItem
        ? tr(`${msg}（若国内网络无法直连，请点击「从本地导入」载入已下载的扩展包）`, `${msg} (If blocked by network, use "Import Local" instead)`)
        : msg;
      onProgress({
        itemId: itemId,
        phase: 'error',
        percent: 0,
        receivedMb: 0,
        totalMb: 0,
        detail: tr(`下载失败：${friendlyMsg}`, `Download failed: ${friendlyMsg}`),
      });
      return `ERR:${friendlyMsg}`;
    } finally {
      this.activeItemId = '';
      this.activeReq = undefined;
      this.cancelRequested = false;
    }
  }

  public async deleteArchive(status: ImageItemStatus): Promise<boolean> {
    if (!status.hasArchive || status.archivePath.length === 0) return false;
    return await native.deleteManagedPathAsync(status.archivePath);
  }

  public async deleteInstalled(status: ImageItemStatus, filesDir?: string): Promise<boolean> {
    if (!status.canDeleteInstalled || !status.installed || status.installedPath.length === 0) return false;
    const ok: boolean = await native.deleteManagedPathAsync(status.installedPath);
    if (status.id === 'redroid14' && filesDir && filesDir.length > 0) {
      const altManaged: string = `${filesDir}/images/redroid14`;
      const altLegacy: string = `${filesDir}/rootfs14`;
      if (altManaged !== status.installedPath && pathExistsSync(altManaged)) {
        await native.deleteManagedPathAsync(altManaged);
      }
      if (altLegacy !== status.installedPath && pathExistsSync(altLegacy)) {
        await native.deleteManagedPathAsync(altLegacy);
      }
    }
    return ok;
  }
}

export const imageManager: ImageManagerService = new ImageManagerService();
