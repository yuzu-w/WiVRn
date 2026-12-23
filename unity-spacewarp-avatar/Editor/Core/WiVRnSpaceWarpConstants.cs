namespace WiVRn.SpaceWarp.Avatar.Editor
{
    /// <summary>
    /// Locked binary contract (v1) shared with DXVK DxbcCompiler (vrchat-dfr-linux)
    /// and WiVRn SpaceWarp (WVD1 v3). Do NOT change magic literals without updating DXVK.
    /// </summary>
    public static class WiVRnSpaceWarpConstants
    {
        public const string LogPrefix = "[WiVRn SpaceWarp Avatar]";

        // ShaderLab / HLSL property name (runtime value is strictly 0.0 -> zero visual impact).
        public const string TagPropertyName = "_WiVRnMvTag";
        public const string TagPropertyLine = "[HideInInspector] _WiVRnMvTag (\"WiVRn MV Tag\", Float) = 0.0";

        // 32-bit normal finite IEEE-754 float bit patterns (guaranteed no NaN/Inf/subnormal):
        //   0x3F57564Du == 0.841160595417022705078125f -> paired with unity_ObjectToWorld[0].x
        //   0x3F535731u == 0.825549185276031494140625f -> paired with UNITY_MATRIX_VP[0].x (passKind=0, Main)
        //   0x3F535732u == 0.825549244880676269531250f -> paired with UNITY_MATRIX_VP[0].x (passKind=1, Outline)
        public const uint MagicModelU32 = 0x3F57564Du;
        public const uint MagicVpMainU32 = 0x3F535731u;
        public const uint MagicVpOutlineU32 = 0x3F535732u;

        public const string MagicModelHex = "0x3F57564Du";
        public const string MagicVpMainHex = "0x3F535731u";
        public const string MagicVpOutlineHex = "0x3F535732u";

        // Sentinel comment inserted into patched shaders so we never double-patch.
        public const string PatchedMarkerComment = "// WIVRN_SPACEWARP_MV_TAGGED_V1";

        // Temporary workspace under Assets/ for cloned shaders & includes (gitignored / cleaned up).
        public const string GeneratedRootFolder = "Assets/__WiVRnSpaceWarpTemp__";
        public const string GeneratedShadersFolder = GeneratedRootFolder + "/Shaders";
        public const string GeneratedShaderNamePrefix = "Hidden/WiVRnSpaceWarp/";
    }
}
