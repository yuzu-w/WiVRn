using System;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using UnityEditor;
using UnityEngine;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    internal sealed class ShaderPatchResult
    {
        public bool Success;
        public Shader PatchedShader;
        public string PatchedAssetPath;
        public int PassesPatched;
        public int PassesSkipped;
        public string Summary;
    }

    /// <summary>
    /// Non-destructively clones a Unity Shader into Assets/__WiVRnSpaceWarpTemp__/Shaders/
    /// and injects the anti-DCE DXBC vertex shader signature (v1 contract) into qualifying passes.
    /// </summary>
    internal sealed class ShaderTagPatcher
    {
        private struct TextEdit
        {
            public int Start;
            public int Length;
            public string Replacement;
        }

        public static ShaderPatchResult PatchShader(
            Shader originalShader,
            bool tagOutlinePasses,
            bool verboseLogging)
        {
            var patcher = new ShaderTagPatcher(WiVRnSpaceWarpSettings.CameraDiagnostics);
            var result = patcher.PatchShaderInternal(
                originalShader,
                tagOutlinePasses,
                verboseLogging,
                new HashSet<string>(StringComparer.OrdinalIgnoreCase),
                new Dictionary<string, ShaderPatchResult>(StringComparer.OrdinalIgnoreCase));
            if (!result.Success && patcher.cameraDiagnostics)
            {
                Debug.LogWarning($"{WiVRnSpaceWarpConstants.LogPrefix} Camera tag failed ({result.Summary}), retrying with MV only.");
                return new ShaderTagPatcher(false).PatchShaderInternal(
                    originalShader, tagOutlinePasses, verboseLogging,
                    new HashSet<string>(StringComparer.OrdinalIgnoreCase),
                    new Dictionary<string, ShaderPatchResult>(StringComparer.OrdinalIgnoreCase));
            }
            return result;
        }

        private readonly bool cameraDiagnostics;
        private ShaderTagPatcher(bool enabled) => cameraDiagnostics = enabled;

        private ShaderPatchResult PatchShaderInternal(
            Shader originalShader,
            bool tagOutlinePasses,
            bool verboseLogging,
            HashSet<string> activeStack,
            Dictionary<string, ShaderPatchResult> memo)
        {
            var result = new ShaderPatchResult();
            if (originalShader == null)
            {
                result.Summary = "null shader";
                return result;
            }

            string origUnityPath = AssetDatabase.GetAssetPath(originalShader);
            if (string.IsNullOrEmpty(origUnityPath) ||
                origUnityPath.StartsWith("Resources/", StringComparison.OrdinalIgnoreCase))
            {
                result.Summary = $"built-in binary shader '{originalShader.name}' has no editable source ({origUnityPath})";
                return result;
            }

            string memoKey = $"{origUnityPath}|{tagOutlinePasses}";
            if (memo.TryGetValue(memoKey, out var cached))
                return cached;
            if (!activeStack.Add(memoKey))
            {
                result.Summary = $"cyclic UsePass reference to '{originalShader.name}'";
                return result;
            }

            try
            {
            string origDiskPath = ShaderIncludeResolver.ResolveToDiskPath(origUnityPath);
            if (string.IsNullOrEmpty(origDiskPath) || !File.Exists(origDiskPath))
            {
                result.Summary = $"cannot locate shader source on disk: {origUnityPath}";
                return result;
            }

            string origSource = File.ReadAllText(origDiskPath).Replace("\r\n", "\n").Replace("\r", "\n");
            if (origSource.Contains(WiVRnSpaceWarpConstants.PatchedMarkerComment))
            {
                result.Success = true;
                result.PatchedShader = originalShader;
                result.PatchedAssetPath = origUnityPath;
                result.Summary = "already tagged";
                memo[memoKey] = result;
                return result;
            }

            string version = cameraDiagnostics ? "v3-camera" : "v2";
            string hashKey = ComputeShortHash($"{version}|{origUnityPath}|{origSource.Length}|{tagOutlinePasses}|{ComputeShortHash(origSource)}");
            string outDirUnity = $"{WiVRnSpaceWarpConstants.GeneratedShadersFolder}/{hashKey}";
            string outDirDisk = Path.GetFullPath(Path.Combine(ShaderIncludeResolver.ProjectRoot, outDirUnity));
            Directory.CreateDirectory(outDirDisk);

            string safeFileName = SanitizeFileName(Path.GetFileNameWithoutExtension(origUnityPath)) + "_WiVRnMV.shader";
            string outShaderUnity = $"{outDirUnity}/{safeFileName}";
            string outShaderDisk = Path.Combine(outDirDisk, safeFileName);

            var existingCached = AssetDatabase.LoadAssetAtPath<Shader>(outShaderUnity);
            if (existingCached != null && !ShaderUtil.ShaderHasError(existingCached))
            {
                result.Success = true;
                result.PatchedShader = existingCached;
                result.PatchedAssetPath = outShaderUnity;
                result.Summary = "cached (already tagged)";
                return result;
            }

            // Rewrite shader name to Hidden/WiVRnSpaceWarp/<hash>/<originalName> so it never collides in Shader.Find
            string patchedSource = RewriteShaderHeaderName(origSource, hashKey, originalShader.name);

            // Collect transitive includes for signature/struct lookup
            var transitiveIncludes = ShaderIncludeResolver.CollectTransitiveIncludes(origUnityPath, patchedSource);
            var combinedForStructLookup = new StringBuilder(patchedSource.Length + 65536);
            combinedForStructLookup.AppendLine(patchedSource);
            foreach (var inc in transitiveIncludes)
                combinedForStructLookup.AppendLine(inc.Content);
            string allSourcesCombined = combinedForStructLookup.ToString();

            string uniformGuard = BuildUniformGuard(allSourcesCombined);
            var passes = ShaderLabParser.FindAllPasses(patchedSource);
            var usePasses = ShaderLabParser.FindUsePasses(patchedSource);
            var edits = new List<TextEdit>();
            var clonedIncludeOverrides = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);

            // 1. Ensure _WiVRnMvTag exists in Properties { ... }
            // MUST maskStrings=true so JSON braces inside Poiyomi's multiline property strings never fool brace matching!
            string cleanForProps = ShaderLabParser.StripCommentsPreserveIndices(patchedSource, maskStrings: true);
            var propsSpan = ShaderLabParser.FindKeywordBraceBlock(cleanForProps, "Properties");
            if (propsSpan != null)
            {
                string propsContent = patchedSource.Substring(propsSpan.Start, propsSpan.Length);
                if (!Regex.IsMatch(propsContent, @"\b" + WiVRnSpaceWarpConstants.TagPropertyName + @"\b"))
                {
                    edits.Add(new TextEdit
                    {
                        Start = propsSpan.End,
                        Length = 0,
                        Replacement = "\n        " + WiVRnSpaceWarpConstants.TagPropertyLine + "\n    "
                    });
                }
            }

            // 2a. Recursively patch qualifying UsePass targets (critical for LilToon 2.x UsePass "Hidden/ltspass_*/FORWARD")
            int passesPatched = 0;
            int passesSkipped = 0;

            foreach (var up in usePasses)
            {
                if (ShaderLabParser.ShouldSkipUsePass(up, tagOutlinePasses, out string upSkip))
                {
                    passesSkipped++;
                    if (verboseLogging)
                        Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Skip UsePass '{up.ShaderName}/{up.PassName}': {upSkip}");
                    continue;
                }

                var refShader = Shader.Find(up.ShaderName);
                if (refShader == null)
                {
                    passesSkipped++;
                    if (verboseLogging)
                        Debug.LogWarning($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] UsePass target '{up.ShaderName}' not found via Shader.Find");
                    continue;
                }

                var refRes = PatchShaderInternal(refShader, tagOutlinePasses, verboseLogging, activeStack, memo);
                if (refRes.Success && refRes.PatchedShader != null)
                {
                    edits.Add(new TextEdit
                    {
                        Start = up.QuoteStart + 1,
                        Length = up.QuoteEnd - up.QuoteStart - 1,
                        Replacement = $"{refRes.PatchedShader.name}/{up.PassName}"
                    });
                    passesPatched++;
                    if (verboseLogging)
                        Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Redirected UsePass '{up.ShaderName}/{up.PassName}' -> '{refRes.PatchedShader.name}/{up.PassName}'");
                }
                else
                {
                    passesSkipped++;
                    if (verboseLogging)
                        Debug.LogWarning($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Could not patch UsePass target '{up.ShaderName}': {refRes.Summary}");
                }
            }

            // 2b. Patch each qualifying inline Pass
            foreach (var pass in passes)
            {
                if (ShaderLabParser.ShouldSkipPass(pass, tagOutlinePasses, out string skipReason))
                {
                    passesSkipped++;
                    if (verboseLogging)
                        Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Skip Pass #{pass.PassIndex} ({pass.Name ?? "unnamed"}): {skipReason}");
                    continue;
                }

                string vpMagicHex = pass.IsOutline
                    ? WiVRnSpaceWarpConstants.MagicVpOutlineHex
                    : WiVRnSpaceWarpConstants.MagicVpMainHex;

                if (!string.IsNullOrEmpty(pass.SurfacePragmaLine))
                {
                    if (TryPatchSurfacePass(pass, patchedSource, uniformGuard, vpMagicHex, edits, out string surfNote))
                    {
                        passesPatched++;
                        if (verboseLogging)
                            Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Patched Surface Pass #{pass.PassIndex}: {surfNote}");
                    }
                    else
                    {
                        passesSkipped++;
                        if (verboseLogging)
                            Debug.LogWarning($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Could not patch Surface Pass #{pass.PassIndex}: {surfNote}");
                    }
                    continue;
                }

                if (TryPatchVertexPass(
                        pass,
                        patchedSource,
                        origUnityPath,
                        transitiveIncludes,
                        allSourcesCombined,
                        uniformGuard,
                        outDirUnity,
                        outDirDisk,
                        vpMagicHex,
                        edits,
                        clonedIncludeOverrides,
                        out string vertNote))
                {
                    passesPatched++;
                    if (verboseLogging)
                        Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Patched Vertex Pass #{pass.PassIndex} ({pass.VertexPragmaName}): {vertNote}");
                }
                else
                {
                    passesSkipped++;
                    if (verboseLogging)
                        Debug.LogWarning($"{WiVRnSpaceWarpConstants.LogPrefix} [{originalShader.name}] Could not patch Vertex Pass #{pass.PassIndex} ({pass.VertexPragmaName}): {vertNote}");
                }
            }

            result.PassesPatched = passesPatched;
            result.PassesSkipped = passesSkipped;

            if (passesPatched == 0)
            {
                result.Summary = $"no qualifying passes patched (skipped={passesSkipped})";
                return result;
            }

            // Apply edits in descending index order so offsets stay valid
            string finalShaderText = ApplyEdits(patchedSource, edits);

            // Rewrite all relative #include paths in the cloned .shader (and apply any cloned include overrides)
            finalShaderText = ShaderIncludeResolver.RewriteRelativeIncludes(finalShaderText, origUnityPath, clonedIncludeOverrides);
            finalShaderText = (WiVRnSpaceWarpConstants.PatchedMarkerComment + "\n" + finalShaderText).Replace("\r\n", "\n").Replace("\r", "\n");

            File.WriteAllText(outShaderDisk, finalShaderText, new UTF8Encoding(false));
            foreach (string clonedIncUnity in clonedIncludeOverrides.Values)
                AssetDatabase.ImportAsset(clonedIncUnity, ImportAssetOptions.ForceSynchronousImport);
            AssetDatabase.ImportAsset(outShaderUnity, ImportAssetOptions.ForceSynchronousImport);

            var loadedShader = AssetDatabase.LoadAssetAtPath<Shader>(outShaderUnity);
            if (loadedShader == null)
            {
                result.Summary = $"failed to load generated shader asset at {outShaderUnity}";
                return result;
            }

            if (ShaderUtil.ShaderHasError(loadedShader))
            {
                var msgs = ShaderUtil.GetShaderMessages(loadedShader);
                string firstErr = msgs != null && msgs.Length > 0 ? msgs[0].message : "unknown compile error";
                result.Summary = $"generated shader has compile error: {firstErr}";
                return result;
            }

            result.Success = true;
            result.PatchedShader = loadedShader;
            result.PatchedAssetPath = outShaderUnity;
            result.Summary = $"patched {passesPatched} pass(es), skipped {passesSkipped}";
            return result;
            }
            finally
            {
                activeStack.Remove(memoKey);
                memo[memoKey] = result;
            }
        }

        private bool TryPatchSurfacePass(
            ShaderPassInfo pass,
            string shaderSrc,
            string uniformGuard,
            string vpMagicHex,
            List<TextEdit> edits,
            out string note)
        {
            if (string.IsNullOrEmpty(pass.ExistingSurfaceVertexFunc))
            {
                string wrapperName = $"__wivrn_mv_surf_vert_p{pass.PassIndex}";
                string newPragmaLine = pass.SurfacePragmaLine.TrimEnd() + $" vertex:{wrapperName}";
                edits.Add(new TextEdit
                {
                    Start = pass.SurfacePragmaLineStart,
                    Length = pass.SurfacePragmaLineLength,
                    Replacement = newPragmaLine
                });

                string injection = $@"
{uniformGuard}
void {wrapperName}(inout appdata_full v)
{{
#if defined(SHADER_API_D3D11)
{BuildPositionTag("v.vertex", vpMagicHex)}
#endif
}}
";
                edits.Add(new TextEdit
                {
                    Start = pass.ProgramBodySpan.End,
                    Length = 0,
                    Replacement = injection
                });
                note = $"added surface vertex modifier {wrapperName}";
                return true;
            }

            // Existing vertex:func modifier inside the shader source itself
            var sig = ShaderLabParser.FindFunctionDefinition(shaderSrc, pass.ExistingSurfaceVertexFunc);
            if (sig != null && sig.Params.Count >= 1)
            {
                string pName = sig.Params[0].Name;
                string injection = $@"
#if defined(SHADER_API_D3D11)
{BuildPositionTag($"{pName}.vertex", vpMagicHex)}
#endif
";
                edits.Add(new TextEdit
                {
                    Start = pass.ProgramBodySpan.Start,
                    Length = 0,
                    Replacement = uniformGuard
                });
                edits.Add(new TextEdit
                {
                    Start = sig.BodyCloseBrace,
                    Length = 0,
                    Replacement = injection
                });
                note = $"injected into existing surface vertex modifier {pass.ExistingSurfaceVertexFunc}";
                return true;
            }

            note = $"existing surface vertex modifier '{pass.ExistingSurfaceVertexFunc}' not found in shader body";
            return false;
        }

        private bool TryPatchVertexPass(
            ShaderPassInfo pass,
            string shaderSrc,
            string origShaderUnityPath,
            List<ResolvedIncludeFile> transitiveIncludes,
            string allSourcesCombined,
            string uniformGuard,
            string outDirUnity,
            string outDirDisk,
            string vpMagicHex,
            List<TextEdit> edits,
            Dictionary<string, string> clonedIncludeOverrides,
            out string note)
        {
            string vertName = pass.VertexPragmaName;

            // Search order for `<vertFunc>`:
            // 1. Inside this Pass's program block
            // 2. Inside CG/HLSLINCLUDE blocks in this .shader
            // 3. Inside transitive #include files
            ParsedFunctionSig sig = null;
            string definingFileUnity = null;
            string definingFileSource = null;

            string passProgSrc = shaderSrc.Substring(pass.ProgramBodySpan.Start, pass.ProgramBodySpan.Length);
            sig = ShaderLabParser.FindFunctionDefinition(passProgSrc, vertName);
            if (sig != null)
            {
                // Adjust indices to full shaderSrc
                sig.DefinitionStart += pass.ProgramBodySpan.Start;
                sig.BodyOpenBrace += pass.ProgramBodySpan.Start;
                sig.BodyCloseBrace += pass.ProgramBodySpan.Start;
                definingFileSource = shaderSrc;
            }
            else
            {
                var incBlocks = ShaderLabParser.ExtractIncludeBlocks(shaderSrc);
                foreach (var ib in incBlocks)
                {
                    string incTxt = shaderSrc.Substring(ib.Start, ib.Length);
                    var found = ShaderLabParser.FindFunctionDefinition(incTxt, vertName);
                    if (found != null)
                    {
                        found.DefinitionStart += ib.Start;
                        found.BodyOpenBrace += ib.Start;
                        found.BodyCloseBrace += ib.Start;
                        sig = found;
                        definingFileSource = shaderSrc;
                        break;
                    }
                }
            }

            if (sig == null)
            {
                foreach (var inc in transitiveIncludes)
                {
                    var found = ShaderLabParser.FindFunctionDefinition(inc.Content, vertName);
                    if (found != null)
                    {
                        sig = found;
                        definingFileUnity = inc.UnityPath;
                        definingFileSource = inc.Content;
                        break;
                    }
                }
            }

            if (sig == null)
            {
                note = $"vertex function '{vertName}' definition not found";
                return false;
            }

            // Determine how SV_POSITION is emitted by `sig`
            bool directFloat4Pos =
                string.Equals(sig.ReturnType, "float4", StringComparison.Ordinal) &&
                !string.IsNullOrEmpty(sig.ReturnSemantic) &&
                (sig.ReturnSemantic.Equals("SV_POSITION", StringComparison.OrdinalIgnoreCase) ||
                 sig.ReturnSemantic.Equals("POSITION", StringComparison.OrdinalIgnoreCase));

            string posFieldName = null;
            string outStructParamName = null;

            if (!directFloat4Pos)
            {
                if (!string.Equals(sig.ReturnType, "void", StringComparison.Ordinal))
                {
                    posFieldName = ShaderLabParser.FindSvPositionFieldName(allSourcesCombined, sig.ReturnType);
                }
                else
                {
                    // Check `out` parameter carrying struct or `: SV_POSITION`
                    foreach (var p in sig.Params)
                    {
                        if (p.Qualifiers.IndexOf("out", StringComparison.Ordinal) < 0)
                            continue;
                        if (!string.IsNullOrEmpty(p.Semantic) &&
                            (p.Semantic.Equals("SV_POSITION", StringComparison.OrdinalIgnoreCase) ||
                             p.Semantic.Equals("POSITION", StringComparison.OrdinalIgnoreCase)))
                        {
                            outStructParamName = p.Name;
                            posFieldName = ""; // directly float4 out param
                            break;
                        }
                        string f = ShaderLabParser.FindSvPositionFieldName(allSourcesCombined, p.TypeName);
                        if (!string.IsNullOrEmpty(f))
                        {
                            outStructParamName = p.Name;
                            posFieldName = f;
                            break;
                        }
                    }
                }

                if (posFieldName == null)
                {
                    note = $"could not locate SV_POSITION field on return type '{sig.ReturnType}'";
                    return false;
                }
            }

            // Tier 1 (Preferred, zero external .hlsl cloning):
            // Emit a clean wrapper function at the end of this Pass's CGPROGRAM/HLSLPROGRAM and redirect #pragma vertex.
            if (!sig.ParamsHavePreprocessor && sig.Params.Count > 0)
            {
                string wrapperName = $"__wivrn_mv_vert_p{pass.PassIndex}";
                var callArgs = new List<string>(sig.Params.Count);
                foreach (var p in sig.Params)
                    callArgs.Add(p.Name);
                string argList = string.Join(", ", callArgs);

                string wrapperCode;
                if (directFloat4Pos)
                {
                    wrapperCode = $@"
{uniformGuard}
float4 {wrapperName}({sig.RawParams}) : {sig.ReturnSemantic}
{{
    float4 __wivrn_p = {vertName}({argList});
#if defined(SHADER_API_D3D11)
{BuildPositionTag("__wivrn_p", vpMagicHex)}
#endif
    return __wivrn_p;
}}
";
                }
                else if (string.Equals(sig.ReturnType, "void", StringComparison.Ordinal))
                {
                    string targetExpr = string.IsNullOrEmpty(posFieldName)
                        ? outStructParamName
                        : $"{outStructParamName}.{posFieldName}";
                    wrapperCode = $@"
{uniformGuard}
void {wrapperName}({sig.RawParams})
{{
    {vertName}({argList});
#if defined(SHADER_API_D3D11)
{BuildPositionTag(targetExpr, vpMagicHex)}
#endif
}}
";
                }
                else
                {
                    wrapperCode = $@"
{uniformGuard}
{sig.ReturnType} {wrapperName}({sig.RawParams})
{{
    {sig.ReturnType} __wivrn_o = {vertName}({argList});
#if defined(SHADER_API_D3D11)
{BuildPositionTag($"__wivrn_o.{posFieldName}", vpMagicHex)}
#endif
    return __wivrn_o;
}}
";
                }

                // Replace `#pragma vertex <vertName>` -> `#pragma vertex __wivrn_mv_vert_p<N>`
                string oldLine = shaderSrc.Substring(pass.VertexPragmaLineStart, pass.VertexPragmaLineLength);
                string newLine = Regex.Replace(
                    oldLine,
                    @"(#\s*pragma\s+vertex\s+)" + Regex.Escape(vertName) + @"\b",
                    "$1" + wrapperName);

                edits.Add(new TextEdit
                {
                    Start = pass.VertexPragmaLineStart,
                    Length = pass.VertexPragmaLineLength,
                    Replacement = newLine
                });
                edits.Add(new TextEdit
                {
                    Start = pass.ProgramBodySpan.End,
                    Length = 0,
                    Replacement = wrapperCode
                });

                note = $"Tier-1 wrapper {wrapperName} (pos={(directFloat4Pos ? "SV_POSITION" : posFieldName)})";
                return true;
            }

            // Tier 2 (Fallback when parameter list contains #if preprocessor directives):
            // Patch return statements directly inside the defining file (cloning include into temp dir if external).
            if (definingFileUnity == null)
            {
                // Defined inside the .shader file itself
                var bodyEdits = BuildReturnInjectionEdits(definingFileSource, sig, directFloat4Pos, posFieldName, vpMagicHex);
                if (bodyEdits.Count == 0)
                {
                    note = "Tier-2 fallback found no return statement in shader-local vert body";
                    return false;
                }
                edits.Add(new TextEdit
                {
                    Start = pass.ProgramBodySpan.Start,
                    Length = 0,
                    Replacement = uniformGuard
                });
                edits.AddRange(bodyEdits);
                note = $"Tier-2 direct return patch in .shader ({bodyEdits.Count} return site(s))";
                return true;
            }
            else
            {
                // Clone only the defining include into temp folder and redirect include chain if direct
                var bodyEdits = BuildReturnInjectionEdits(definingFileSource, sig, directFloat4Pos, posFieldName, vpMagicHex);
                if (bodyEdits.Count == 0)
                {
                    note = $"Tier-2 fallback found no return statement in '{definingFileUnity}'";
                    return false;
                }
                string patchedInc = uniformGuard + "\n" + ApplyEdits(definingFileSource, bodyEdits);
                patchedInc = ShaderIncludeResolver.RewriteRelativeIncludes(patchedInc, definingFileUnity);

                string incFileName = $"inc_{ComputeShortHash(definingFileUnity)}_{SanitizeFileName(Path.GetFileName(definingFileUnity))}";
                string clonedIncUnity = $"{outDirUnity}/{incFileName}";
                string clonedIncDisk = Path.Combine(outDirDisk, incFileName);
                File.WriteAllText(clonedIncDisk, patchedInc, new UTF8Encoding(false));
                clonedIncludeOverrides[definingFileUnity] = clonedIncUnity;

                // Also clone any intermediate include that directly references definingFileUnity
                PropagateIncludeOverrides(transitiveIncludes, outDirUnity, outDirDisk, clonedIncludeOverrides);

                note = $"Tier-2 cloned include '{incFileName}' ({bodyEdits.Count} return site(s))";
                return true;
            }
        }

        private static void PropagateIncludeOverrides(
            List<ResolvedIncludeFile> includes,
            string outDirUnity,
            string outDirDisk,
            Dictionary<string, string> overrides)
        {
            bool changed = true;
            int guard = 0;
            while (changed && guard++ < 8)
            {
                changed = false;
                foreach (var inc in includes)
                {
                    if (overrides.ContainsKey(inc.UnityPath))
                        continue;
                    string rewritten = ShaderIncludeResolver.RewriteRelativeIncludes(inc.Content, inc.UnityPath, overrides);
                    string baseline = ShaderIncludeResolver.RewriteRelativeIncludes(inc.Content, inc.UnityPath, null);
                    if (!string.Equals(rewritten, baseline, StringComparison.Ordinal))
                    {
                        string fname = $"inc_{ComputeShortHash(inc.UnityPath)}_{SanitizeFileName(Path.GetFileName(inc.UnityPath))}";
                        string dstUnity = $"{outDirUnity}/{fname}";
                        File.WriteAllText(Path.Combine(outDirDisk, fname), rewritten, new UTF8Encoding(false));
                        overrides[inc.UnityPath] = dstUnity;
                        changed = true;
                    }
                }
            }
        }

        private List<TextEdit> BuildReturnInjectionEdits(
            string src,
            ParsedFunctionSig sig,
            bool directFloat4Pos,
            string posFieldName,
            string vpMagicHex)
        {
            var outEdits = new List<TextEdit>();
            string body = src.Substring(sig.BodyOpenBrace + 1, sig.BodyCloseBrace - sig.BodyOpenBrace - 1);
            string cleanBody = ShaderLabParser.StripCommentsPreserveIndices(body, maskStrings: true);

            var retRx = new Regex(@"\breturn\s+([^;]+);");
            foreach (Match m in retRx.Matches(cleanBody))
            {
                string expr = body.Substring(m.Groups[1].Index, m.Groups[1].Length).Trim();
                string repl;
                if (directFloat4Pos)
                {
                    repl = $@"{{ float4 __wivrn_p = ({expr});
#if defined(SHADER_API_D3D11)
{BuildPositionTag("__wivrn_p", vpMagicHex)}
#endif
    return __wivrn_p; }}";
                }
                else
                {
                    repl = $@"{{ {sig.ReturnType} __wivrn_o = ({expr});
#if defined(SHADER_API_D3D11)
{BuildPositionTag($"__wivrn_o.{posFieldName}", vpMagicHex)}
#endif
    return __wivrn_o; }}";
                }

                outEdits.Add(new TextEdit
                {
                    Start = sig.BodyOpenBrace + 1 + m.Index,
                    Length = m.Length,
                    Replacement = repl
                });
            }

            return outEdits;
        }

        // Order and field widths match DXVK 0011. Never add VRChat globals to
        // ShaderLab Properties, which would shadow values provided by the game.
        private static readonly (string type, string name)[] CameraFields =
        {
            ("float", "_VRChatMirrorMode"),
            ("float", "_VRChatCameraMode"),
            ("float", "_VRChatFaceMirrorMode"),
            ("float3", "_VRChatScreenCameraPos"),
            ("float4", "_VRChatScreenCameraRot"),
            ("float3", "_VRChatMirrorCameraPos")
        };

        private string BuildUniformGuard(string sources)
        {
            var declarations = new StringBuilder();
            if (cameraDiagnostics)
            {
                var clean = ShaderLabParser.StripCommentsPreserveIndices(sources, maskStrings: true);
                declarations.AppendLine("#if defined(SHADER_API_D3D11)");
                foreach (var field in CameraFields)
                {
                    // Reuse existing declarations in the shader or its includes.
                    if (!Regex.IsMatch(clean, @"\b(?:float|half|fixed)[1-4]?\s+" + field.name + @"\b"))
                        declarations.AppendLine($"uniform {field.type} {field.name};");
                }
                declarations.AppendLine("#endif");
            }
            return $@"
#ifndef WIVRN_MV_TAG_DECLARED
#define WIVRN_MV_TAG_DECLARED
uniform float {WiVRnSpaceWarpConstants.TagPropertyName};
{declarations}#endif
";
        }

        private string BuildPositionTag(string pos, string vpMagicHex)
        {
            const string tag = WiVRnSpaceWarpConstants.TagPropertyName;
            string baseTag = $@"    {pos}.x += {tag} * (asfloat({WiVRnSpaceWarpConstants.MagicModelHex}) + unity_ObjectToWorld[0].x);
    {pos}.y += {tag} * (asfloat({vpMagicHex}) + UNITY_MATRIX_VP[0].x);";
            if (!cameraDiagnostics)
                return baseTag;

            // abs keeps the optimizer from merging the six constants.
            var terms = new string[CameraFields.Length];
            for (int i = 0; i < terms.Length; i++)
            {
                var field = CameraFields[i];
                string value = field.name + (field.type == "float" ? "" : ".x");
                terms[i] = $"abs(asfloat(0x{0x3F434101 + i:X8}u) + {value})";
            }
            return baseTag + $"\n    {pos}.z += {tag} * (" + string.Join(" + ", terms) + ");";
        }

        private static string RewriteShaderHeaderName(string src, string hashKey, string origName)
        {
            string newName = WiVRnSpaceWarpConstants.GeneratedShaderNamePrefix + hashKey + "/" + origName.Replace("\"", "");
            return Regex.Replace(
                src,
                @"(Shader\s*"")([^""]+)("")",
                m => m.Groups[1].Value + newName + m.Groups[3].Value,
                RegexOptions.IgnoreCase,
                TimeSpan.FromSeconds(1));
        }

        private static string ApplyEdits(string src, List<TextEdit> edits)
        {
            edits.Sort((a, b) => b.Start.CompareTo(a.Start));
            var sb = new StringBuilder(src);
            foreach (var e in edits)
            {
                sb.Remove(e.Start, e.Length);
                sb.Insert(e.Start, e.Replacement);
            }
            return sb.ToString();
        }

        private static string ComputeShortHash(string input)
        {
            using (var sha = SHA256.Create())
            {
                byte[] bytes = sha.ComputeHash(Encoding.UTF8.GetBytes(input));
                var sb = new StringBuilder(16);
                for (int i = 0; i < 8; i++)
                    sb.Append(bytes[i].ToString("x2"));
                return sb.ToString();
            }
        }

        private static string SanitizeFileName(string name)
        {
            var sb = new StringBuilder(name.Length);
            foreach (char c in name)
                sb.Append(char.IsLetterOrDigit(c) || c == '_' || c == '-' || c == '.' ? c : '_');
            return sb.ToString();
        }
    }
}
