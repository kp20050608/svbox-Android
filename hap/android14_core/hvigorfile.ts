import { hvigor, HvigorNode, HvigorPlugin } from '@ohos/hvigor';
import { hspTasks, OhosAppContext, OhosHspContext, OhosPluginId } from '@ohos/hvigor-ohos-plugin';

function svboxHspTargetPlugin(): HvigorPlugin {
  return {
    pluginId: 'svboxHspTargetPlugin',
    apply(node: HvigorNode): void {
      hvigor.nodesEvaluated(() => {
        const rootNode = node.getParentNode();
        const appCtx = rootNode?.getContext(OhosPluginId.OHOS_APP_PLUGIN) as OhosAppContext | undefined;
        const hspCtx = node.getContext(OhosPluginId.OHOS_HSP_PLUGIN) as OhosHspContext | undefined;
        if (!appCtx || !hspCtx) {
          return;
        }
        const productName = appCtx.getCurrentProduct()?.getProductName();
        const modOpt = hspCtx.getModuleJsonOpt();
        if (modOpt && modOpt.module) {
          if (productName === 'phone' || productName === 'phoneLocal') {
            const localPcTest = (productName === 'phoneLocal') || (process.env['SVBOX_PHONE_LOCAL_PC_TEST'] === '1');
            modOpt.module.deviceTypes = localPcTest ? ['phone', '2in1'] : ['phone'];
            modOpt.module.deliveryWithInstall = localPcTest || process.env['SVBOX_HSP_DELIVERY_WITH_INSTALL'] === '1';
            if (localPcTest) {
              const bpOpt = hspCtx.getBuildProfileOpt();
              if (bpOpt && Array.isArray(bpOpt.targets)) {
                for (const t of bpOpt.targets) {
                  if (t && t.name === 'phone' && t.config) {
                    t.config.deviceType = ['phone', '2in1'];
                  }
                }
                hspCtx.setBuildProfileOpt(bpOpt);
              }
            }
          } else {
            modOpt.module.deviceTypes = ['2in1', 'tablet'];
            modOpt.module.deliveryWithInstall = true;
          }
          hspCtx.setModuleJsonOpt(modOpt);
        }
      });
    },
  };
}

export default {
  system: hspTasks, /* Built-in plugin of Hvigor. It cannot be modified. */
  plugins: [svboxHspTargetPlugin()],
};
