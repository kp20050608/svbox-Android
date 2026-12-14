import { hvigor, HvigorNode, HvigorPlugin } from '@ohos/hvigor';
import { hapTasks, OhosAppContext, OhosHapContext, OhosPluginId } from '@ohos/hvigor-ohos-plugin';

const PHONE_STRIP_PERMS = new Set<string>([
  'ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY',
  'ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY',
  'ohos.permission.READ_WRITE_DOWNLOAD_DIRECTORY',
  'ohos.permission.READ_WRITE_DOCUMENTS_DIRECTORY',
  'ohos.permission.READ_WRITE_DESKTOP_DIRECTORY',
  'ohos.permission.READ_PASTEBOARD',
  'ohos.permission.WRITE_IMAGEVIDEO',
]);

function svboxPhoneTargetPlugin(): HvigorPlugin {
  return {
    pluginId: 'svboxPhoneTargetPlugin',
    apply(node: HvigorNode): void {
      hvigor.nodesEvaluated(() => {
        const rootNode = node.getParentNode();
        const appCtx = rootNode?.getContext(OhosPluginId.OHOS_APP_PLUGIN) as OhosAppContext | undefined;
        const hapCtx = node.getContext(OhosPluginId.OHOS_HAP_PLUGIN) as OhosHapContext | undefined;
        if (!appCtx || !hapCtx) {
          return;
        }
        const productName = appCtx.getCurrentProduct()?.getProductName();
        const buildMode = appCtx.getBuildMode();

        // When building a PC/tablet debug HAP (or explicitly requesting SVBOX_PC_FORT_DEBUG=1),
        // also declare ALLOW_EXECUTABLE_FORT_MEMORY in module.json5 so developers can test
        // real Tier 2 Wasm JIT + WasmCache alongside Tier 1 Native on HarmonyOS PC via hda debug signing.
        // Release default builds NEVER include FORT ACL (keeping AppGallery PC/tablet audit pure).
        const isPhoneProduct = (productName === 'phone' || productName === 'phoneLocal');
        if (!isPhoneProduct) {
          if (process.env['SVBOX_ZERO_WCM_TEST'] === '1') {
            const modOpt = hapCtx.getModuleJsonOpt();
            if (modOpt && modOpt.module && Array.isArray(modOpt.module.requestPermissions)) {
              modOpt.module.requestPermissions = modOpt.module.requestPermissions.filter(
                (p) => p.name !== 'ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY'
              );
              hapCtx.setModuleJsonOpt(modOpt);
            }
            const bpOpt = hapCtx.getBuildProfileOpt();
            if (bpOpt && bpOpt.buildOption && bpOpt.buildOption.externalNativeOptions) {
              bpOpt.buildOption.externalNativeOptions.arguments = '-DSVBOX_ZERO_WCM_TEST=1';
              hapCtx.setBuildProfileOpt(bpOpt);
            }
          }
          if (process.env['SVBOX_ZERO_WCM_TEST'] !== '1' &&
              (buildMode === 'debug' || process.env['SVBOX_PC_FORT_DEBUG'] === '1')) {
            const modOpt = hapCtx.getModuleJsonOpt();
            if (modOpt && modOpt.module) {
              const perms = Array.isArray(modOpt.module.requestPermissions)
                ? modOpt.module.requestPermissions
                : [];
              if (!perms.some((p) => p.name === 'ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY')) {
                perms.push({ name: 'ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY' });
                modOpt.module.requestPermissions = perms;
                hapCtx.setModuleJsonOpt(modOpt);
              }
            }
          }
          return;
        }

        // Per Huawei faqs-access-control-24: same AppID (org.svbox.android),
        // v0.2.0 phone HAP keeps ZERO sensitive ACLs (Tier 1S Signed-HSP Native 1.0x)
        // and targets deviceTypes=["phone"] (or ["phone","2in1"] ONLY when
        // SVBOX_PHONE_LOCAL_PC_TEST=1 is explicitly set for local HAD-W32 validation).
        const localPcTest = (productName === 'phoneLocal') || (process.env['SVBOX_PHONE_LOCAL_PC_TEST'] === '1');
        const modOpt = hapCtx.getModuleJsonOpt();
        if (modOpt && modOpt.module) {
          modOpt.module.deviceTypes = localPcTest ? ['phone', '2in1'] : ['phone'];

          if (productName === 'phoneLocal' && Array.isArray(modOpt.module.abilities)) {
            for (const ab of modOpt.module.abilities) {
              if (ab && ab.name === 'EntryAbility') {
                ab.label = '$string:EntryAbility_label_phone_test';
              }
            }
          }

          const origPerms = Array.isArray(modOpt.module.requestPermissions)
            ? modOpt.module.requestPermissions
            : [];
          const phonePerms = origPerms.filter((p) => !PHONE_STRIP_PERMS.has(p.name));
          if (process.env['SVBOX_PHONE_ADD_FORT'] === '1' &&
              !phonePerms.some((p) => p.name === 'ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY')) {
            phonePerms.push({ name: 'ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY' });
          }
          if (localPcTest && process.env['SVBOX_PHONE_ADD_WCM'] === '1' &&
              !phonePerms.some((p) => p.name === 'ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY')) {
            phonePerms.push({ name: 'ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY' });
          }
          modOpt.module.requestPermissions = phonePerms;

          if (Array.isArray(modOpt.module.extensionAbilities)) {
            modOpt.module.extensionAbilities = modOpt.module.extensionAbilities.filter(
              (ext) => ext.type !== 'statusBarView'
            );
          }
          hapCtx.setModuleJsonOpt(modOpt);
        }

        // Pass -DSVBOX_PHONE_TARGET=1 to CMake only for the phone product
        const bpOpt = hapCtx.getBuildProfileOpt();
        if (bpOpt) {
          if (bpOpt.buildOption && bpOpt.buildOption.externalNativeOptions) {
            bpOpt.buildOption.externalNativeOptions.arguments =
              (localPcTest && process.env['SVBOX_PHONE_ADD_WCM'] === '1')
                ? '-DSVBOX_PHONE_TARGET=1 -DSVBOX_PHONE_LOCAL_WCM_TEST=1'
                : '-DSVBOX_PHONE_TARGET=1';
          }
          if (localPcTest && Array.isArray(bpOpt.targets)) {
            for (const t of bpOpt.targets) {
              if (t && t.name === 'phone' && t.config) {
                t.config.deviceType = ['phone', '2in1'];
              }
            }
          }
          hapCtx.setBuildProfileOpt(bpOpt);
        }
      });
    },
  };
}

export default {
  system: hapTasks,  /* Built-in plugin of Hvigor. It cannot be modified. */
  plugins: [svboxPhoneTargetPlugin()],
};
