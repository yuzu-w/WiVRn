using UnityEditor;
using UnityEngine;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    public static class WiVRnSpaceWarpMenu
    {
        private const string MenuRoot = "Tools/WiVRn SpaceWarp/";
        private const string MenuAutoTag = MenuRoot + "Auto-Tag Avatars on Build";
        private const string MenuDeduplicate = MenuRoot + "Deduplicate Shared Meshes";
        private const string MenuOutline = MenuRoot + "Tag Outline Passes (Experimental)";
        private const string MenuVerbose = MenuRoot + "Verbose Logging";

        private const string MenuCamera = MenuRoot + "Tag VRChat Camera Globals (Diagnostic)";

        [MenuItem(MenuCamera, false, 14)]
        private static void ToggleCamera()
        {
            WiVRnSpaceWarpSettings.CameraDiagnostics = !WiVRnSpaceWarpSettings.CameraDiagnostics;
        }

        [MenuItem(MenuCamera, true)]
        private static bool ValidateCamera()
        {
            Menu.SetChecked(MenuCamera, WiVRnSpaceWarpSettings.CameraDiagnostics);
            return true;
        }

        [MenuItem(MenuAutoTag, false, 10)]
        private static void ToggleAutoTag()
        {
            WiVRnSpaceWarpSettings.AutoTagOnBuild = !WiVRnSpaceWarpSettings.AutoTagOnBuild;
        }

        [MenuItem(MenuAutoTag, true)]
        private static bool ValidateAutoTag()
        {
            Menu.SetChecked(MenuAutoTag, WiVRnSpaceWarpSettings.AutoTagOnBuild);
            return true;
        }

        [MenuItem(MenuDeduplicate, false, 11)]
        private static void ToggleDeduplicate()
        {
            WiVRnSpaceWarpSettings.DeduplicateSharedMeshes = !WiVRnSpaceWarpSettings.DeduplicateSharedMeshes;
        }

        [MenuItem(MenuDeduplicate, true)]
        private static bool ValidateDeduplicate()
        {
            Menu.SetChecked(MenuDeduplicate, WiVRnSpaceWarpSettings.DeduplicateSharedMeshes);
            return true;
        }

        [MenuItem(MenuOutline, false, 12)]
        private static void ToggleOutline()
        {
            WiVRnSpaceWarpSettings.TagOutlinePasses = !WiVRnSpaceWarpSettings.TagOutlinePasses;
        }

        [MenuItem(MenuOutline, true)]
        private static bool ValidateOutline()
        {
            Menu.SetChecked(MenuOutline, WiVRnSpaceWarpSettings.TagOutlinePasses);
            return true;
        }

        [MenuItem(MenuVerbose, false, 13)]
        private static void ToggleVerbose()
        {
            WiVRnSpaceWarpSettings.VerboseLogging = !WiVRnSpaceWarpSettings.VerboseLogging;
        }

        [MenuItem(MenuVerbose, true)]
        private static bool ValidateVerbose()
        {
            Menu.SetChecked(MenuVerbose, WiVRnSpaceWarpSettings.VerboseLogging);
            return true;
        }

        [MenuItem(MenuRoot + "Dry-Run Audit Selected Avatar Shaders", false, 30)]
        private static void DryRunSelectedAvatar()
        {
            var go = Selection.activeGameObject;
            if (go == null)
            {
                EditorUtility.DisplayDialog(
                    "WiVRn SpaceWarp Avatar",
                    "Please select an Avatar root GameObject in the Hierarchy first.",
                    "OK");
                return;
            }

            var opts = AvatarSpaceWarpProcessor.ResolveOptions(go, dryRun: true);
            opts.Enabled = true;
            opts.VerboseLogging = true;
            var report = AvatarSpaceWarpProcessor.ProcessAvatar(go, opts);
            EditorUtility.DisplayDialog(
                "WiVRn SpaceWarp Dry-Run Audit",
                $"Avatar: {go.name}\n" +
                $"Renderers scanned: {report.RenderersScanned}\n" +
                $"Materials collected: {report.MaterialsCollected}\n" +
                $"Shaders patched: {report.ShadersPatched} / {report.ShadersTotal}\n" +
                $"Shaders fallback/untagged: {report.ShadersFailed}\n\n" +
                "Check the Console for per-shader details.",
                "OK");
        }

        [MenuItem(MenuRoot + "Clean Generated Temp Shaders", false, 50)]
        private static void CleanTempShaders()
        {
            if (AssetDatabase.IsValidFolder(WiVRnSpaceWarpConstants.GeneratedRootFolder))
            {
                AssetDatabase.DeleteAsset(WiVRnSpaceWarpConstants.GeneratedRootFolder);
                AssetDatabase.Refresh();
                Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} Cleaned {WiVRnSpaceWarpConstants.GeneratedRootFolder}.");
            }
            else
            {
                Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} Temp shader folder does not exist.");
            }
        }
    }
}
