using UnityEngine;
#if WIVRN_HAS_VRC_SDKBASE || WIVRN_HAS_VRCSDK_AVATARS
using VRC.SDKBase;
#endif

namespace WiVRn.SpaceWarp.Avatar
{
    /// <summary>
    /// Optional per-avatar configuration component for WiVRn SpaceWarp Avatar MV Tagger.
    /// Automatically stripped during avatar build (and marked IEditorOnly for VRCSDK).
    /// Even without adding this component, the NDMF/VRCSDK build hook runs automatically
    /// when "Tools/WiVRn SpaceWarp/Auto-Tag Avatars on Build" is enabled.
    /// </summary>
    [DisallowMultipleComponent]
    [AddComponentMenu("WiVRn SpaceWarp/Avatar MV Tagger Config")]
    public sealed class WiVRnSpaceWarpAvatarConfig : MonoBehaviour
#if WIVRN_HAS_VRC_SDKBASE || WIVRN_HAS_VRCSDK_AVATARS
        , IEditorOnly
#endif
    {
        [Tooltip("Enable DXBC vertex shader signature injection for this avatar during build.")]
        public bool enabledForAvatar = true;

        [Tooltip("Clone meshes shared by multiple Renderers on this avatar so each Renderer gets a unique static IndexBuffer handle in DXVK.")]
        public bool deduplicateSharedMeshes = true;

        [Tooltip("Also tag Cull-Front / Outline passes using the separate outline magic (passKind=1). Disabled by default to avoid overlapping main-pass depth/MV.")]
        public bool tagOutlinePasses = false;

        [Tooltip("Log detailed per-shader patching diagnostics to the Unity Console during build.")]
        public bool verboseLogging = false;
    }
}
