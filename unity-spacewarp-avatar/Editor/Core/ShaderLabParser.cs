using System;
using System.Collections.Generic;
using System.Text;
using System.Text.RegularExpressions;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    internal sealed class TextSpan
    {
        public int Start;
        public int Length;
        public int End => Start + Length;
    }

    internal sealed class ShaderPassInfo
    {
        public int PassIndex;
        public TextSpan OuterSpan;         // "Pass { ... }"
        public TextSpan BodySpan;          // inside "{ ... }"
        public string Name;
        public string LightMode;
        public bool ZWriteOff;
        public bool CullFront;
        public bool IsOutline;
        public bool HasGeometryPragma;
        public bool HasTessellationPragma;
        public string ProgramStartToken;   // "CGPROGRAM" or "HLSLPROGRAM"
        public string ProgramEndToken;     // "ENDCG" or "ENDHLSL"
        public TextSpan ProgramBodySpan;   // code between CGPROGRAM/HLSLPROGRAM and ENDCG/ENDHLSL
        public string VertexPragmaName;    // from #pragma vertex <name>
        public int VertexPragmaLineStart;
        public int VertexPragmaLineLength;
        public string SurfacePragmaLine;   // from #pragma surface ...
        public int SurfacePragmaLineStart;
        public int SurfacePragmaLineLength;
        public string ExistingSurfaceVertexFunc;
    }

    internal sealed class ParsedFunctionSig
    {
        public string ReturnType;
        public string ReturnSemantic;      // e.g. SV_POSITION if directly on function
        public string FunctionName;
        public string RawParams;           // exact text inside (...)
        public bool ParamsHavePreprocessor;
        public List<ParsedParam> Params = new List<ParsedParam>();
        public int DefinitionStart;
        public int BodyOpenBrace;
        public int BodyCloseBrace;
    }

    internal sealed class ParsedParam
    {
        public string Qualifiers;          // in / out / inout
        public string TypeName;
        public string Name;
        public string Semantic;            // e.g. SV_POSITION, SV_VertexID
    }

    internal sealed class UsePassInfo
    {
        public int QuoteStart;         // index of opening '"' in UsePass "Shader/PASS"
        public int QuoteEnd;           // index of closing '"'
        public string ShaderName;      // e.g. "Hidden/ltspass_opaque"
        public string PassName;        // e.g. "FORWARD"
    }

    internal static class ShaderLabParser
    {
        /// <summary>
        /// Replaces comments (// and /* */) with spaces of identical length so character indices match the original source.
        /// String literals are preserved as-is unless maskStrings is true.
        /// </summary>
        public static string StripCommentsPreserveIndices(string src, bool maskStrings = false)
        {
            var chars = src.ToCharArray();
            int n = chars.Length;
            int i = 0;
            while (i < n)
            {
                if (chars[i] == '"')
                {
                    if (maskStrings) chars[i] = ' ';
                    i++;
                    while (i < n)
                    {
                        if (chars[i] == '\\' && i + 1 < n)
                        {
                            if (maskStrings) { chars[i] = ' '; chars[i + 1] = ' '; }
                            i += 2;
                            continue;
                        }
                        bool end = chars[i] == '"';
                        if (maskStrings) chars[i] = ' ';
                        i++;
                        if (end) break;
                    }
                    continue;
                }
                if (chars[i] == '/' && i + 1 < n && chars[i + 1] == '/')
                {
                    while (i < n && chars[i] != '\n' && chars[i] != '\r')
                    {
                        chars[i] = ' ';
                        i++;
                    }
                    continue;
                }
                if (chars[i] == '/' && i + 1 < n && chars[i + 1] == '*')
                {
                    chars[i] = ' ';
                    chars[i + 1] = ' ';
                    i += 2;
                    while (i < n)
                    {
                        if (chars[i] == '*' && i + 1 < n && chars[i + 1] == '/')
                        {
                            chars[i] = ' ';
                            chars[i + 1] = ' ';
                            i += 2;
                            break;
                        }
                        if (chars[i] != '\n' && chars[i] != '\r')
                            chars[i] = ' ';
                        i++;
                    }
                    continue;
                }
                i++;
            }
            return new string(chars);
        }

        public static int FindMatchingBrace(string cleanSrc, int openBraceIdx)
        {
            if (openBraceIdx < 0 || openBraceIdx >= cleanSrc.Length || cleanSrc[openBraceIdx] != '{')
                return -1;
            int depth = 0;
            for (int i = openBraceIdx; i < cleanSrc.Length; i++)
            {
                char c = cleanSrc[i];
                if (c == '{') depth++;
                else if (c == '}')
                {
                    depth--;
                    if (depth == 0) return i;
                }
            }
            return -1;
        }

        public static TextSpan FindKeywordBraceBlock(string cleanSrc, string keyword, int searchStart = 0, int searchEnd = -1)
        {
            if (searchEnd < 0 || searchEnd > cleanSrc.Length) searchEnd = cleanSrc.Length;
            var rx = new Regex(@"\b" + Regex.Escape(keyword) + @"\s*\{", RegexOptions.IgnoreCase);
            var m = rx.Match(cleanSrc, searchStart, searchEnd - searchStart);
            if (!m.Success) return null;
            int openBrace = m.Index + m.Length - 1;
            int closeBrace = FindMatchingBrace(cleanSrc, openBrace);
            if (closeBrace < 0 || closeBrace >= searchEnd) return null;
            return new TextSpan { Start = openBrace + 1, Length = closeBrace - openBrace - 1 };
        }

        public static List<TextSpan> ExtractIncludeBlocks(string src)
        {
            var result = new List<TextSpan>();
            string clean = StripCommentsPreserveIndices(src, maskStrings: false);
            var rx = new Regex(@"\b(CGINCLUDE|HLSLINCLUDE)\b([\s\S]*?)\b(ENDCG|ENDHLSL)\b");
            foreach (Match m in rx.Matches(clean))
            {
                result.Add(new TextSpan
                {
                    Start = m.Groups[2].Index,
                    Length = m.Groups[2].Length
                });
            }
            return result;
        }

        public static List<ShaderPassInfo> FindAllPasses(string src)
        {
            var passes = new List<ShaderPassInfo>();
            string cleanNoStr = StripCommentsPreserveIndices(src, maskStrings: true);
            string cleanWithStr = StripCommentsPreserveIndices(src, maskStrings: false);

            // Mask out CGPROGRAM..ENDCG / HLSLPROGRAM..ENDHLSL / CGINCLUDE..ENDCG / HLSLINCLUDE..ENDHLSL
            // when searching for ShaderLab "Pass {" blocks so HLSL code never fools the ShaderLab scanner.
            var maskChars = cleanNoStr.ToCharArray();
            var progRx = new Regex(@"\b(CGPROGRAM|HLSLPROGRAM|CGINCLUDE|HLSLINCLUDE)\b[\s\S]*?\b(ENDCG|ENDHLSL)\b");
            foreach (Match pm in progRx.Matches(cleanNoStr))
            {
                for (int k = pm.Index; k < pm.Index + pm.Length; k++)
                {
                    if (maskChars[k] != '\n' && maskChars[k] != '\r')
                        maskChars[k] = ' ';
                }
            }
            string shaderLabOnly = new string(maskChars);

            var passRx = new Regex(@"\bPass\s*\{", RegexOptions.IgnoreCase);
            int passIdx = 0;
            foreach (Match m in passRx.Matches(shaderLabOnly))
            {
                // Reject GrabPass / UsePass (word boundary already excludes them, double-check preceding char).
                if (m.Index > 0 && char.IsLetterOrDigit(shaderLabOnly[m.Index - 1]))
                    continue;

                int openBrace = m.Index + m.Length - 1;
                int closeBrace = FindMatchingBrace(shaderLabOnly, openBrace);
                if (closeBrace < 0)
                    continue;

                var info = new ShaderPassInfo
                {
                    PassIndex = passIdx++,
                    OuterSpan = new TextSpan { Start = m.Index, Length = closeBrace - m.Index + 1 },
                    BodySpan = new TextSpan { Start = openBrace + 1, Length = closeBrace - openBrace - 1 }
                };

                string headerOnly = shaderLabOnly.Substring(info.BodySpan.Start, info.BodySpan.Length);
                string rawBodyWithStr = cleanWithStr.Substring(info.BodySpan.Start, info.BodySpan.Length);

                // Extract Name "..."
                var nameMatch = Regex.Match(rawBodyWithStr, @"\bName\s+""([^""]+)""", RegexOptions.IgnoreCase);
                if (nameMatch.Success)
                    info.Name = nameMatch.Groups[1].Value;

                // Extract LightMode tag
                var tagsSpan = FindKeywordBraceBlock(headerOnly, "Tags");
                if (tagsSpan != null)
                {
                    string tagsText = rawBodyWithStr.Substring(tagsSpan.Start, tagsSpan.Length);
                    var lm = Regex.Match(tagsText, @"""LightMode""\s*=\s*""([^""]+)""", RegexOptions.IgnoreCase);
                    if (lm.Success)
                        info.LightMode = lm.Groups[1].Value;
                }

                info.ZWriteOff = Regex.IsMatch(headerOnly, @"\bZWrite\s+(Off|0)\b", RegexOptions.IgnoreCase);
                info.CullFront = Regex.IsMatch(headerOnly, @"\bCull\s+Front\b", RegexOptions.IgnoreCase);
                info.IsOutline = info.CullFront ||
                                 (!string.IsNullOrEmpty(info.Name) &&
                                  info.Name.IndexOf("OUTLINE", StringComparison.OrdinalIgnoreCase) >= 0);

                // Extract CGPROGRAM / HLSLPROGRAM inside this Pass
                var blockMatch = Regex.Match(rawBodyWithStr, @"\b(CGPROGRAM|HLSLPROGRAM)\b([\s\S]*?)\b(ENDCG|ENDHLSL)\b");
                if (blockMatch.Success)
                {
                    info.ProgramStartToken = blockMatch.Groups[1].Value;
                    info.ProgramEndToken = blockMatch.Groups[3].Value;
                    info.ProgramBodySpan = new TextSpan
                    {
                        Start = info.BodySpan.Start + blockMatch.Groups[2].Index,
                        Length = blockMatch.Groups[2].Length
                    };

                    string progClean = cleanWithStr.Substring(info.ProgramBodySpan.Start, info.ProgramBodySpan.Length);
                    info.HasGeometryPragma = Regex.IsMatch(progClean, @"^\s*#\s*pragma\s+geometry\b", RegexOptions.Multiline);
                    info.HasTessellationPragma = Regex.IsMatch(progClean, @"^\s*#\s*pragma\s+(?:hull|domain)\b", RegexOptions.Multiline);

                    var vertM = Regex.Match(progClean, @"^(\s*#\s*pragma\s+vertex\s+([A-Za-z_][A-Za-z0-9_]*)\b[^\r\n]*)", RegexOptions.Multiline);
                    if (vertM.Success)
                    {
                        info.VertexPragmaName = vertM.Groups[2].Value;
                        info.VertexPragmaLineStart = info.ProgramBodySpan.Start + vertM.Index;
                        info.VertexPragmaLineLength = vertM.Length;
                    }

                    var surfM = Regex.Match(progClean, @"^(\s*#\s*pragma\s+surface\s+[^\r\n]+)", RegexOptions.Multiline);
                    if (surfM.Success)
                    {
                        info.SurfacePragmaLine = surfM.Groups[1].Value;
                        info.SurfacePragmaLineStart = info.ProgramBodySpan.Start + surfM.Index;
                        info.SurfacePragmaLineLength = surfM.Length;
                        var svM = Regex.Match(info.SurfacePragmaLine, @"\bvertex\s*:\s*([A-Za-z_][A-Za-z0-9_]*)");
                        if (svM.Success)
                            info.ExistingSurfaceVertexFunc = svM.Groups[1].Value;
                    }
                }

                passes.Add(info);
            }

            // Also detect Unity Surface Shaders whose CGPROGRAM/HLSLPROGRAM lives directly inside SubShader { ... }
            // (without an enclosing Pass { ... } block).
            var topProgRx = new Regex(@"\b(CGPROGRAM|HLSLPROGRAM)\b([\s\S]*?)\b(ENDCG|ENDHLSL)\b");
            foreach (Match bm in topProgRx.Matches(cleanWithStr))
            {
                bool insidePass = false;
                foreach (var p in passes)
                {
                    if (bm.Index >= p.OuterSpan.Start && bm.Index < p.OuterSpan.End)
                    {
                        insidePass = true;
                        break;
                    }
                }
                if (insidePass)
                    continue;

                string progClean = bm.Groups[2].Value;
                var surfM = Regex.Match(progClean, @"^(\s*#\s*pragma\s+surface\s+[^\r\n]+)", RegexOptions.Multiline);
                if (!surfM.Success)
                    continue;

                var info = new ShaderPassInfo
                {
                    PassIndex = passIdx++,
                    OuterSpan = new TextSpan { Start = bm.Index, Length = bm.Length },
                    BodySpan = new TextSpan { Start = bm.Index, Length = bm.Length },
                    Name = "SURFACE",
                    ProgramStartToken = bm.Groups[1].Value,
                    ProgramEndToken = bm.Groups[3].Value,
                    ProgramBodySpan = new TextSpan
                    {
                        Start = bm.Groups[2].Index,
                        Length = bm.Groups[2].Length
                    },
                    HasGeometryPragma = Regex.IsMatch(progClean, @"^\s*#\s*pragma\s+geometry\b", RegexOptions.Multiline),
                    SurfacePragmaLine = surfM.Groups[1].Value,
                    SurfacePragmaLineStart = bm.Groups[2].Index + surfM.Index,
                    SurfacePragmaLineLength = surfM.Length
                };
                var svM = Regex.Match(info.SurfacePragmaLine, @"\bvertex\s*:\s*([A-Za-z_][A-Za-z0-9_]*)");
                if (svM.Success)
                    info.ExistingSurfaceVertexFunc = svM.Groups[1].Value;

                passes.Add(info);
            }

            return passes;
        }

        public static List<UsePassInfo> FindUsePasses(string src)
        {
            var result = new List<UsePassInfo>();
            string clean = StripCommentsPreserveIndices(src, maskStrings: false);
            var maskChars = clean.ToCharArray();
            var progRx = new Regex(@"\b(CGPROGRAM|HLSLPROGRAM|CGINCLUDE|HLSLINCLUDE)\b[\s\S]*?\b(ENDCG|ENDHLSL)\b");
            foreach (Match pm in progRx.Matches(clean))
            {
                for (int k = pm.Index; k < pm.Index + pm.Length; k++)
                {
                    if (maskChars[k] != '\n' && maskChars[k] != '\r')
                        maskChars[k] = ' ';
                }
            }
            string shaderLabOnly = new string(maskChars);

            var rx = new Regex(@"\bUsePass\s+""([^""]+)""", RegexOptions.IgnoreCase);
            foreach (Match m in rx.Matches(shaderLabOnly))
            {
                string val = m.Groups[1].Value;
                int slash = val.LastIndexOf('/');
                if (slash <= 0 || slash >= val.Length - 1)
                    continue;
                result.Add(new UsePassInfo
                {
                    QuoteStart = m.Groups[1].Index - 1,
                    QuoteEnd = m.Groups[1].Index + m.Groups[1].Length,
                    ShaderName = val.Substring(0, slash),
                    PassName = val.Substring(slash + 1)
                });
            }
            return result;
        }

        public static bool ShouldSkipUsePass(UsePassInfo up, bool tagOutlinePasses, out string reason)
        {
            string p = (up.PassName ?? "").ToUpperInvariant();
            if (p == "SHADOW_CASTER" || p == "SHADOWCASTER" || p == "FORWARD_ADD" || p == "FORWARDADD" ||
                p == "META" || p == "DEPTHONLY" || p == "DEPTH_ONLY" || p == "MOTIONVECTORS")
            {
                reason = $"UsePass {up.PassName}";
                return true;
            }
            if (p.Contains("OUTLINE") && !tagOutlinePasses)
            {
                reason = $"UsePass outline {up.PassName} (disabled by config)";
                return true;
            }
            reason = null;
            return false;
        }

        public static bool ShouldSkipPass(ShaderPassInfo pass, bool tagOutlinePasses, out string reason)
        {
            if (pass.ProgramBodySpan == null)
            {
                reason = "no CGPROGRAM/HLSLPROGRAM";
                return true;
            }
            if (pass.HasGeometryPragma)
            {
                reason = "geometry shader pass (GS-generated primitives unsupported)";
                return true;
            }
            if (pass.HasTessellationPragma)
            {
                reason = "tessellation shader pass (hull/domain patch topology unsupported)";
                return true;
            }
            if (!string.IsNullOrEmpty(pass.LightMode))
            {
                string lm = pass.LightMode.ToUpperInvariant();
                if (lm == "SHADOWCASTER" || lm == "FORWARDADD" || lm == "META" ||
                    lm == "MOTIONVECTORS" || lm == "DEPTHONLY" || lm == "SHADOWCOLLECTOR" ||
                    lm == "NEVER")
                {
                    reason = $"LightMode={pass.LightMode}";
                    return true;
                }
            }
            if (pass.ZWriteOff)
            {
                reason = "ZWrite Off";
                return true;
            }
            if (pass.IsOutline && !tagOutlinePasses)
            {
                reason = "Outline/Cull Front pass (disabled by config)";
                return true;
            }
            if (string.IsNullOrEmpty(pass.VertexPragmaName) && string.IsNullOrEmpty(pass.SurfacePragmaLine))
            {
                reason = "no #pragma vertex or #pragma surface";
                return true;
            }
            reason = null;
            return false;
        }

        public static ParsedFunctionSig FindFunctionDefinition(string src, string funcName)
        {
            if (string.IsNullOrEmpty(src) || string.IsNullOrEmpty(funcName))
                return null;

            string clean = StripCommentsPreserveIndices(src, maskStrings: true);
            // Match: <ReturnType> <funcName> ( <params> ) [: <semantic>] {
            var rx = new Regex(
                @"(?:^|[\r\n;}\s])(?:(?:inline|static|extern)\s+)*([A-Za-z_][A-Za-z0-9_]*)\s+" +
                Regex.Escape(funcName) +
                @"\s*\(",
                RegexOptions.Multiline);

            foreach (Match m in rx.Matches(clean))
            {
                string retType = m.Groups[1].Value;
                if (retType == "return" || retType == "else" || retType == "if" || retType == "while" ||
                    retType == "for" || retType == "switch" || retType == "define" || retType == "pragma")
                    continue;

                int openParen = m.Index + m.Length - 1;
                int closeParen = FindMatchingParen(clean, openParen);
                if (closeParen < 0)
                    continue;

                // Scan whitespace and optional ": SEMANTIC" until '{' or ';'
                int cur = closeParen + 1;
                while (cur < clean.Length && char.IsWhiteSpace(clean[cur])) cur++;

                string retSemantic = null;
                if (cur < clean.Length && clean[cur] == ':')
                {
                    cur++;
                    while (cur < clean.Length && char.IsWhiteSpace(clean[cur])) cur++;
                    int semStart = cur;
                    while (cur < clean.Length && (char.IsLetterOrDigit(clean[cur]) || clean[cur] == '_')) cur++;
                    retSemantic = clean.Substring(semStart, cur - semStart);
                    while (cur < clean.Length && char.IsWhiteSpace(clean[cur])) cur++;
                }

                if (cur >= clean.Length || clean[cur] != '{')
                    continue; // forward declaration or function call, not a definition

                int closeBrace = FindMatchingBrace(clean, cur);
                if (closeBrace < 0)
                    continue;

                string rawParams = src.Substring(openParen + 1, closeParen - openParen - 1);
                string cleanParams = clean.Substring(openParen + 1, closeParen - openParen - 1);
                bool hasPreproc = Regex.IsMatch(cleanParams, @"^\s*#", RegexOptions.Multiline);

                var sig = new ParsedFunctionSig
                {
                    ReturnType = retType,
                    ReturnSemantic = retSemantic,
                    FunctionName = funcName,
                    RawParams = rawParams,
                    ParamsHavePreprocessor = hasPreproc,
                    DefinitionStart = m.Groups[1].Index,
                    BodyOpenBrace = cur,
                    BodyCloseBrace = closeBrace
                };

                if (!hasPreproc)
                    ParseParameterList(cleanParams, sig.Params);

                return sig;
            }

            return null;
        }

        private static int FindMatchingParen(string s, int openParen)
        {
            int depth = 0;
            for (int i = openParen; i < s.Length; i++)
            {
                if (s[i] == '(') depth++;
                else if (s[i] == ')')
                {
                    depth--;
                    if (depth == 0) return i;
                }
            }
            return -1;
        }

        private static void ParseParameterList(string cleanParams, List<ParsedParam> outParams)
        {
            string trimmed = cleanParams.Trim();
            if (string.IsNullOrEmpty(trimmed) || trimmed == "void")
                return;

            foreach (string rawPart in trimmed.Split(','))
            {
                string part = rawPart.Trim();
                if (string.IsNullOrEmpty(part)) continue;

                string semantic = null;
                int colon = part.IndexOf(':');
                if (colon >= 0)
                {
                    semantic = part.Substring(colon + 1).Trim();
                    part = part.Substring(0, colon).Trim();
                }

                // Strip default value if any
                int eq = part.IndexOf('=');
                if (eq >= 0)
                    part = part.Substring(0, eq).Trim();

                var tokens = Regex.Split(part, @"\s+");
                if (tokens.Length < 2) continue;

                string name = tokens[tokens.Length - 1];
                string type = tokens[tokens.Length - 2];
                var quals = new StringBuilder();
                for (int i = 0; i < tokens.Length - 2; i++)
                {
                    if (quals.Length > 0) quals.Append(' ');
                    quals.Append(tokens[i]);
                }

                outParams.Add(new ParsedParam
                {
                    Qualifiers = quals.ToString(),
                    TypeName = type,
                    Name = name,
                    Semantic = semantic
                });
            }
        }

        /// <summary>
        /// Finds the field name carrying SV_POSITION (or POSITION) inside `struct <structName>`,
        /// supporting direct declarations, UNITY_POSITION(name), and macro-expanded fields such as LilToon's LIL_V2F_POSITION_CS.
        /// </summary>
        public static string FindSvPositionFieldName(string combinedHlslSources, string structName)
        {
            if (string.IsNullOrEmpty(combinedHlslSources) || string.IsNullOrEmpty(structName))
                return null;

            string clean = StripCommentsPreserveIndices(combinedHlslSources, maskStrings: true);

            // Build macro map for macros expanding to `float4 <field> : SV_POSITION` (e.g. LilToon LIL_V2F_POSITION_CS)
            var macroPosMap = new Dictionary<string, string>(StringComparer.Ordinal)
            {
                ["LIL_V2F_POSITION_CS"] = "positionCS",
                ["LIL_V2F_SHADOW_POSITION_CS"] = "positionCS",
            };
            var macroRx = new Regex(
                @"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+[^\r\n]*?\b(?:float4|half4)\s+([A-Za-z_][A-Za-z0-9_]*)\s*:\s*SV_POSITION\b",
                RegexOptions.Multiline | RegexOptions.IgnoreCase);
            foreach (Match mm in macroRx.Matches(clean))
                macroPosMap[mm.Groups[1].Value] = mm.Groups[2].Value;

            // Search all definitions of `struct <structName> { ... }` (also resolving macro type aliases
            // like LilToon's `#define LIL_V2F_TYPE v2f`).
            var candidateTypes = new List<string> { structName };
            var aliasRx = new Regex(
                @"^\s*#\s*define\s+" + Regex.Escape(structName) + @"\s+([A-Za-z_][A-Za-z0-9_]*)\b",
                RegexOptions.Multiline);
            foreach (Match am in aliasRx.Matches(clean))
            {
                string target = am.Groups[1].Value;
                if (!candidateTypes.Contains(target))
                    candidateTypes.Add(target);
            }

            foreach (string candType in candidateTypes)
            {
                var structRx = new Regex(@"\bstruct\s+" + Regex.Escape(candType) + @"\s*\{");
                foreach (Match sm in structRx.Matches(clean))
                {
                    int openBrace = sm.Index + sm.Length - 1;
                    int closeBrace = FindMatchingBrace(clean, openBrace);
                    if (closeBrace < 0) continue;

                    string body = clean.Substring(openBrace + 1, closeBrace - openBrace - 1);

                    // 1. Explicit `: SV_POSITION` (case-insensitive)
                    var svM = Regex.Match(body, @"\b([A-Za-z_][A-Za-z0-9_]*)\s*:\s*SV_POSITION\b", RegexOptions.IgnoreCase);
                    if (svM.Success)
                        return svM.Groups[1].Value;

                    // 2. UNITY_POSITION(fieldName)
                    var upM = Regex.Match(body, @"\bUNITY_POSITION\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)");
                    if (upM.Success)
                        return upM.Groups[1].Value;

                    // 3. Macro-expanded SV_POSITION field (e.g., LilToon LIL_V2F_POSITION_CS)
                    foreach (var kv in macroPosMap)
                    {
                        if (Regex.IsMatch(body, @"\b" + Regex.Escape(kv.Key) + @"\b"))
                            return kv.Value;
                    }

                    // 4. Legacy `: POSITION`
                    var legacyM = Regex.Match(body, @"\b([A-Za-z_][A-Za-z0-9_]*)\s*:\s*POSITION0?\b", RegexOptions.IgnoreCase);
                    if (legacyM.Success)
                        return legacyM.Groups[1].Value;
                }
            }

            return null;
        }
    }
}
