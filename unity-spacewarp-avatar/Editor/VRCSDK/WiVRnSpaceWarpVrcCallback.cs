#if WIVRN_HAS_VRCSDK_AVATARS
using UnityEngine;
using VRC.SDKBase.Editor.BuildPipeline;

namespace WiVRn.SpaceWarp.Avatar.Editor.VrcSdk
{
    /// <summary>
    /// Late-order VRCSDK preprocess hook (callbackOrder = 20000).
    /// - When NDMF is not installed, this performs the complete avatar tagging pass.
    /// - When NDMF is installed, this acts as a fast idempotent safety pass that catches any
    ///   shaders newly generated after NDMF (for example Poiyomi late shader-locking).
    ///   Already-tagged shaders are skipped immediately via PatchedMarkerComment.
    /// </summary>
    public sealed class WiVRnSpaceWarpVrcCallback : IVRCSDKPreprocessAvatarCallback
    {
        public int callbackOrder => 20000;

        public bool OnPreprocessAvatar(GameObject avatarGameObject)
        {
            if (avatarGameObject == null)
                return true;

            var opts = AvatarSpaceWarpProcessor.ResolveOptions(avatarGameObject);
            AvatarSpaceWarpProcessor.ProcessAvatar(avatarGameObject, opts);
            return true;
        }
    }
}
#endif
