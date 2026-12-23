using System;
using System.Collections.Generic;
using System.IO;
using System.Text.RegularExpressions;
using UnityEditor;
using PackageInfo = UnityEditor.PackageManager.PackageInfo;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    internal sealed class ResolvedIncludeFile
    {
        public string UnityPath;     // e.g. "Packages/jp.lilxyzw.liltoon/Shader/Includes/lil_common_vert.hlsl" or "Assets/..."
        public string DiskPath;      // absolute filesystem path
        public string Content;
    }

    /// <summary>
    /// Resolves Unity ShaderLab / HLSL #include paths across Assets/, Packages/ (including PackageCache),
    /// and Unity's built-in CGIncludes directory.
    /// </summary>
    internal static class ShaderIncludeResolver
    {
        private static readonly Regex IncludeRx = new Regex(
            @"^([ \t]*#\s*include(?:_with_pragmas)?\s*""([^""]+)"")",
            RegexOptions.Multiline);

        public static string ProjectRoot => Path.GetFullPath(Path.Combine(UnityEngine.Application.dataPath, ".."));

        public static string BuiltinCgIncludesDir =>
            Path.Combine(EditorApplication.applicationContentsPath, "CGIncludes");

        public static string ResolveToDiskPath(string unityPath)
        {
            if (string.IsNullOrEmpty(unityPath))
                return null;

            string norm = unityPath.Replace('\\', '/');
            if (norm.StartsWith("Assets/", StringComparison.OrdinalIgnoreCase))
            {
                string full = Path.GetFullPath(Path.Combine(ProjectRoot, norm));
                return File.Exists(full) ? full : null;
            }

            if (norm.StartsWith("Packages/", StringComparison.OrdinalIgnoreCase))
            {
                // First try direct relative path (embedded packages)
                string direct = Path.GetFullPath(Path.Combine(ProjectRoot, norm));
                if (File.Exists(direct))
                    return direct;

                // Resolve via PackageManager (handles Library/PackageCache & local file: packages)
                var pkg = PackageInfo.FindForAssetPath(norm);
                if (pkg != null && !string.IsNullOrEmpty(pkg.resolvedPath))
                {
                    string prefix = "Packages/" + pkg.name + "/";
                    if (norm.StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
                    {
                        string rel = norm.Substring(prefix.Length);
                        string resolved = Path.GetFullPath(Path.Combine(pkg.resolvedPath, rel));
                        if (File.Exists(resolved))
                            return resolved;
                    }
                }
            }

            if (Path.IsPathRooted(norm) && File.Exists(norm))
                return norm;

            return null;
        }

        public static bool TryResolveInclude(
            string currentUnityPath,
            string includeExpr,
            out string resolvedUnityPath,
            out string resolvedDiskPath)
        {
            resolvedUnityPath = null;
            resolvedDiskPath = null;

            if (string.IsNullOrEmpty(includeExpr))
                return false;

            string inc = includeExpr.Replace('\\', '/').Trim();

            // 1. Explicit Assets/ or Packages/ path
            if (inc.StartsWith("Assets/", StringComparison.OrdinalIgnoreCase) ||
                inc.StartsWith("Packages/", StringComparison.OrdinalIgnoreCase))
            {
                string norm = NormalizeUnityPath(inc);
                string disk = ResolveToDiskPath(norm);
                if (disk != null)
                {
                    resolvedUnityPath = norm;
                    resolvedDiskPath = disk;
                    return true;
                }
            }

            // 2. Relative to current file's Unity virtual directory
            if (!string.IsNullOrEmpty(currentUnityPath))
            {
                string curDir = Path.GetDirectoryName(currentUnityPath.Replace('\\', '/'))?.Replace('\\', '/') ?? "";
                if (!string.IsNullOrEmpty(curDir))
                {
                    string candidate = NormalizeUnityPath(curDir + "/" + inc);
                    string disk = ResolveToDiskPath(candidate);
                    if (disk != null)
                    {
                        resolvedUnityPath = candidate;
                        resolvedDiskPath = disk;
                        return true;
                    }
                }
            }

            // 3. Relative to Assets/ root (Unity allows #include "MyFolder/foo.cginc" relative to Assets/)
            {
                string candidate = NormalizeUnityPath("Assets/" + inc);
                string disk = ResolveToDiskPath(candidate);
                if (disk != null)
                {
                    resolvedUnityPath = candidate;
                    resolvedDiskPath = disk;
                    return true;
                }
            }

            // 4. Unity built-in CGIncludes (keep original include expression, no rewrite needed)
            {
                string builtin = Path.Combine(BuiltinCgIncludesDir, inc);
                if (File.Exists(builtin))
                {
                    resolvedUnityPath = inc; // bare built-in include name (e.g. "UnityCG.cginc")
                    resolvedDiskPath = builtin;
                    return true;
                }
            }

            return false;
        }

        /// <summary>
        /// Rewrites relative #include "..." directives in `sourceText` to canonical Unity paths
        /// ("Packages/..." or "Assets/...") so the file still compiles when cloned into GeneratedShadersFolder.
        /// Built-in CGIncludes (like "UnityCG.cginc") are left untouched.
        /// </summary>
        public static string RewriteRelativeIncludes(
            string sourceText,
            string originalUnityPath,
            Dictionary<string, string> includeOverrides = null)
        {
            return IncludeRx.Replace(sourceText, m =>
            {
                string fullDirective = m.Groups[1].Value;
                string incExpr = m.Groups[2].Value;

                if (!TryResolveInclude(originalUnityPath, incExpr, out string resUnity, out _))
                    return fullDirective;

                if (includeOverrides != null && includeOverrides.TryGetValue(resUnity, out string overriddenPath))
                    resUnity = overriddenPath;

                // Keep built-in bare names unchanged (no leading Assets/ or Packages/)
                if (string.Equals(resUnity, incExpr, StringComparison.Ordinal))
                    return fullDirective;

                int q1 = fullDirective.IndexOf('"');
                int q2 = fullDirective.LastIndexOf('"');
                if (q1 < 0 || q2 <= q1)
                    return fullDirective;

                return fullDirective.Substring(0, q1 + 1) + resUnity + fullDirective.Substring(q2);
            });
        }

        /// <summary>
        /// Recursively collects all reachable project/package include files (excluding Unity built-in CGIncludes
        /// unless requested) in DFS order starting from `sourceText`.
        /// </summary>
        public static List<ResolvedIncludeFile> CollectTransitiveIncludes(
            string rootUnityPath,
            string rootSourceText,
            int maxFiles = 128)
        {
            var collected = new List<ResolvedIncludeFile>();
            var visited = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

            void Visit(string curUnityPath, string text)
            {
                if (collected.Count >= maxFiles) return;
                string clean = ShaderLabParser.StripCommentsPreserveIndices(text, maskStrings: false);
                foreach (Match m in IncludeRx.Matches(clean))
                {
                    if (collected.Count >= maxFiles) break;
                    string incExpr = m.Groups[2].Value;
                    if (!TryResolveInclude(curUnityPath, incExpr, out string resUnity, out string resDisk))
                        continue;

                    // Skip Unity built-in CGIncludes for function-definition search (never defines avatar vert)
                    if (!resUnity.StartsWith("Assets/", StringComparison.OrdinalIgnoreCase) &&
                        !resUnity.StartsWith("Packages/", StringComparison.OrdinalIgnoreCase))
                        continue;

                    if (!visited.Add(resUnity))
                        continue;

                    string content;
                    try { content = File.ReadAllText(resDisk); }
                    catch { continue; }

                    collected.Add(new ResolvedIncludeFile
                    {
                        UnityPath = resUnity,
                        DiskPath = resDisk,
                        Content = content
                    });

                    Visit(resUnity, content);
                }
            }

            Visit(rootUnityPath, rootSourceText);
            return collected;
        }

        public static string NormalizeUnityPath(string path)
        {
            var parts = path.Replace('\\', '/').Split('/');
            var stack = new List<string>(parts.Length);
            foreach (string p in parts)
            {
                if (string.IsNullOrEmpty(p) || p == ".") continue;
                if (p == "..")
                {
                    if (stack.Count > 0) stack.RemoveAt(stack.Count - 1);
                    continue;
                }
                stack.Add(p);
            }
            return string.Join("/", stack);
        }
    }
}
