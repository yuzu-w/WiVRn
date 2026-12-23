#if WIVRN_HAS_NDMF
using nadena.dev.ndmf;
using UnityEditor;
using UnityEngine;

[assembly: ExportsPlugin(typeof(WiVRn.SpaceWarp.Avatar.Editor.Ndmf.WiVRnSpaceWarpNdmfPlugin))]

namespace WiVRn.SpaceWarp.Avatar.Editor.Ndmf
{
    public sealed class WiVRnSpaceWarpNdmfPlugin : Plugin<WiVRnSpaceWarpNdmfPlugin>
    {
        public override string QualifiedName => "io.github.wivrn.spacewarp-avatar";
        public override string DisplayName => "WiVRn SpaceWarp Avatar MV Tagger";

        protected override void Configure()
        {
            InPhase(BuildPhase.Optimizing)
                .AfterPlugin("nadena.dev.modular-avatar")
                .AfterPlugin("com.vrcfury.vrcfury")
                .AfterPlugin("com.anatawa12.avatar-optimizer")
                .Run("Tag Avatar Shaders for WiVRn SpaceWarp", ctx =>
                {
                    var opts = AvatarSpaceWarpProcessor.ResolveOptions(ctx.AvatarRootObject);
                    AvatarSpaceWarpProcessor.ProcessAvatar(
                        ctx.AvatarRootObject,
                        opts,
                        asset =>
                        {
                            if (asset != null && ctx.AssetContainer != null && !AssetDatabase.Contains(asset))
                                AssetDatabase.AddObjectToAsset(asset, ctx.AssetContainer);
                        });
                });
        }
    }
}
#endif
