using UnityEditor;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    public static class WiVRnSpaceWarpSettings
    {
        private const string PrefAutoTag = "WiVRn.SpaceWarp.Avatar.AutoTagOnBuild";
        private const string PrefDeduplicateMeshes = "WiVRn.SpaceWarp.Avatar.DeduplicateSharedMeshes";
        private const string PrefTagOutlines = "WiVRn.SpaceWarp.Avatar.TagOutlinePasses";
        private const string PrefVerbose = "WiVRn.SpaceWarp.Avatar.VerboseLogging";

        public static bool AutoTagOnBuild
        {
            get => EditorPrefs.GetBool(PrefAutoTag, true);
            set => EditorPrefs.SetBool(PrefAutoTag, value);
        }

        public static bool DeduplicateSharedMeshes
        {
            get => EditorPrefs.GetBool(PrefDeduplicateMeshes, true);
            set => EditorPrefs.SetBool(PrefDeduplicateMeshes, value);
        }

        public static bool TagOutlinePasses
        {
            get => EditorPrefs.GetBool(PrefTagOutlines, false);
            set => EditorPrefs.SetBool(PrefTagOutlines, value);
        }

        public static bool CameraDiagnostics
        {
            get => EditorPrefs.GetBool("WiVRn.SpaceWarp.Avatar.CameraDiagnostics", false);
            set => EditorPrefs.SetBool("WiVRn.SpaceWarp.Avatar.CameraDiagnostics", value);
        }

        public static bool VerboseLogging
        {
            get => EditorPrefs.GetBool(PrefVerbose, false);
            set => EditorPrefs.SetBool(PrefVerbose, value);
        }
    }
}
