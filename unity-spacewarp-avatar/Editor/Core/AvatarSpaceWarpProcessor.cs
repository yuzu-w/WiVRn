using System;
using System.Collections.Generic;
using System.Reflection;
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;
using Object = UnityEngine.Object;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    public sealed class AvatarProcessOptions
    {
        public bool Enabled = true;
        public bool DeduplicateSharedMeshes = true;
        public bool TagOutlinePasses = false;
        public bool VerboseLogging = false;
        public bool StripConfigComponents = true;
        public bool DryRun = false;
    }

    public sealed class AvatarProcessReport
    {
        public int RenderersScanned;
        public int MaterialsCollected;
        public int ShadersTotal;
        public int ShadersPatched;
        public int ShadersFailed;
        public int MaterialsReassigned;
        public int ClipsUpdated;
        public int MeshesDeduplicated;
    }

    /// <summary>
    /// End-to-end non-destructive Avatar build processor:
    ///   1. Collects all Materials & Shaders across Renderers and Playable Layer AnimationClips.
    ///   2. Patches each unique Shader into a cloned Hidden/WiVRnSpaceWarp/... shader with anti-DCE magic.
    ///   3. Clones affected Materials (never mutating project Material assets) and binds patched Shaders + _WiVRnMvTag = 0.
    ///   4. Rewrites Renderer.sharedMaterials and cloned AnimationClip PPtrCurves to reference the tagged Materials.
    ///   5. Optionally clones Meshes shared by multiple Renderers so every Renderer gets a unique static IndexBuffer ID in DXVK.
    ///   6. Strips WiVRnSpaceWarpAvatarConfig components before VRCSDK upload validation.
    /// </summary>
    public static class AvatarSpaceWarpProcessor
    {
        public static AvatarProcessOptions ResolveOptions(GameObject avatarRoot, bool dryRun = false)
        {
            var opts = new AvatarProcessOptions
            {
                Enabled = WiVRnSpaceWarpSettings.AutoTagOnBuild,
                DeduplicateSharedMeshes = WiVRnSpaceWarpSettings.DeduplicateSharedMeshes,
                TagOutlinePasses = WiVRnSpaceWarpSettings.TagOutlinePasses,
                VerboseLogging = WiVRnSpaceWarpSettings.VerboseLogging,
                StripConfigComponents = !dryRun,
                DryRun = dryRun
            };

            if (avatarRoot != null)
            {
                var cfg = avatarRoot.GetComponentInChildren<WiVRnSpaceWarpAvatarConfig>(true);
                if (cfg != null)
                {
                    opts.Enabled = cfg.enabledForAvatar;
                    opts.DeduplicateSharedMeshes = cfg.deduplicateSharedMeshes;
                    opts.TagOutlinePasses = cfg.tagOutlinePasses;
                    opts.VerboseLogging = cfg.verboseLogging || opts.VerboseLogging;
                }
            }

            return opts;
        }

        public static AvatarProcessReport ProcessAvatar(
            GameObject avatarRoot,
            AvatarProcessOptions options,
            Action<Object> registerGeneratedAsset = null)
        {
            var report = new AvatarProcessReport();
            if (avatarRoot == null)
                return report;

            if (!options.Enabled)
            {
                if (options.StripConfigComponents)
                    StripConfigComponents(avatarRoot);
                if (options.VerboseLogging)
                    Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} Disabled for '{avatarRoot.name}', skipping.");
                return report;
            }

            var collected = AvatarMaterialCollector.Collect(avatarRoot);
            report.RenderersScanned = collected.Renderers.Count;
            report.MaterialsCollected = collected.UniqueMaterials.Count;
            report.ShadersTotal = collected.UniqueShaders.Count;

            // 1. Patch each unique shader
            var shaderMap = new Dictionary<Shader, Shader>();
            foreach (var origShader in collected.UniqueShaders)
            {
                var res = ShaderTagPatcher.PatchShader(origShader, options.TagOutlinePasses, options.VerboseLogging);
                if (res.Success && res.PatchedShader != null)
                {
                    shaderMap[origShader] = res.PatchedShader;
                    report.ShadersPatched++;
                    if (options.VerboseLogging)
                        Debug.Log($"{WiVRnSpaceWarpConstants.LogPrefix} Shader OK: '{origShader.name}' -> {res.Summary}");
                }
                else
                {
                    report.ShadersFailed++;
                    Debug.LogWarning($"{WiVRnSpaceWarpConstants.LogPrefix} Shader fallback (untagged): '{origShader.name}' ({res.Summary})");
                }
            }

            if (options.DryRun)
            {
                Debug.Log(
                    $"{WiVRnSpaceWarpConstants.LogPrefix} [Dry-Run] Avatar '{avatarRoot.name}': " +
                    $"renderers={report.RenderersScanned}, materials={report.MaterialsCollected}, " +
                    $"shaders={report.ShadersPatched}/{report.ShadersTotal} patched (failed={report.ShadersFailed}), " +
                    $"materialSwapClips={collected.ClipsWithMaterialSwaps.Count}");
                return report;
            }

            // 2. Clone every Material whose Shader was patched (non-destructive: original .mat stays untouched)
            var materialMap = new Dictionary<Material, Material>();
            foreach (var origMat in collected.UniqueMaterials)
            {
                if (origMat == null || origMat.shader == null) continue;
                if (!shaderMap.TryGetValue(origMat.shader, out Shader patchedShader)) continue;
                if (patchedShader == origMat.shader) continue;

                var matClone = new Material(origMat)
                {
                    name = origMat.name + "_WiVRnMV"
                };
                int savedRenderQueue = origMat.renderQueue;
                matClone.shader = patchedShader;
                matClone.renderQueue = savedRenderQueue;
                matClone.SetFloat(WiVRnSpaceWarpConstants.TagPropertyName, 0.0f);

                registerGeneratedAsset?.Invoke(matClone);
                materialMap[origMat] = matClone;
            }

            // 3. Reassign Renderers
            foreach (var r in collected.Renderers)
            {
                if (r == null) continue;
                var shared = r.sharedMaterials;
                if (shared == null || shared.Length == 0) continue;

                bool dirty = false;
                for (int i = 0; i < shared.Length; i++)
                {
                    if (shared[i] != null && materialMap.TryGetValue(shared[i], out Material cloned))
                    {
                        shared[i] = cloned;
                        dirty = true;
                        report.MaterialsReassigned++;
                    }
                }
                if (dirty)
                    r.sharedMaterials = shared;
            }

            // 4. Update Material swap keyframes in AnimatorControllers (cloning clips & controllers non-destructively)
            if (collected.ClipsWithMaterialSwaps.Count > 0 && materialMap.Count > 0)
            {
                report.ClipsUpdated = RewriteAnimatedMaterialSwaps(avatarRoot, materialMap, registerGeneratedAsset);
            }

            // 5. Deduplicate shared Meshes across multiple Renderers on this avatar
            if (options.DeduplicateSharedMeshes)
            {
                report.MeshesDeduplicated = DeduplicateSharedMeshes(collected.Renderers, registerGeneratedAsset);
            }

            // 6. Strip config components so VRCSDK upload never sees extra scripts
            if (options.StripConfigComponents)
            {
                StripConfigComponents(avatarRoot);
            }

            Debug.Log(
                $"{WiVRnSpaceWarpConstants.LogPrefix} Tagged avatar '{avatarRoot.name}': " +
                $"shaders={report.ShadersPatched}/{report.ShadersTotal} (fallback={report.ShadersFailed}), " +
                $"materialSlots={report.MaterialsReassigned}, animClips={report.ClipsUpdated}, " +
                $"meshesDeduplicated={report.MeshesDeduplicated}");

            return report;
        }

        private static int DeduplicateSharedMeshes(List<Renderer> renderers, Action<Object> registerGeneratedAsset)
        {
            var seenMeshes = new HashSet<Mesh>();
            int clonedCount = 0;

            foreach (var r in renderers)
            {
                if (r == null) continue;

                if (r is SkinnedMeshRenderer smr && smr.sharedMesh != null)
                {
                    if (!seenMeshes.Add(smr.sharedMesh))
                    {
                        var clone = Object.Instantiate(smr.sharedMesh);
                        clone.name = smr.sharedMesh.name + "_WiVRnUnique_" + clonedCount;
                        registerGeneratedAsset?.Invoke(clone);
                        smr.sharedMesh = clone;
                        clonedCount++;
                    }
                }
                else if (r is MeshRenderer)
                {
                    var mf = r.GetComponent<MeshFilter>();
                    if (mf != null && mf.sharedMesh != null && !seenMeshes.Add(mf.sharedMesh))
                    {
                        var clone = Object.Instantiate(mf.sharedMesh);
                        clone.name = mf.sharedMesh.name + "_WiVRnUnique_" + clonedCount;
                        registerGeneratedAsset?.Invoke(clone);
                        mf.sharedMesh = clone;
                        clonedCount++;
                    }
                }
            }

            return clonedCount;
        }

        private static int RewriteAnimatedMaterialSwaps(
            GameObject avatarRoot,
            Dictionary<Material, Material> materialMap,
            Action<Object> registerGeneratedAsset)
        {
            var clipClones = new Dictionary<AnimationClip, AnimationClip>();
            int updatedClipCount = 0;

            AnimationClip GetOrCloneClip(AnimationClip orig)
            {
                if (orig == null) return null;
                if (clipClones.TryGetValue(orig, out var existing))
                    return existing;

                var bindings = AnimationUtility.GetObjectReferenceCurveBindings(orig);
                bool needsClone = false;
                if (bindings != null)
                {
                    foreach (var b in bindings)
                    {
                        if (b.type == null || !typeof(Renderer).IsAssignableFrom(b.type)) continue;
                        var keys = AnimationUtility.GetObjectReferenceCurve(orig, b);
                        if (keys == null) continue;
                        foreach (var k in keys)
                        {
                            if (k.value is Material m && materialMap.ContainsKey(m))
                            {
                                needsClone = true;
                                break;
                            }
                        }
                        if (needsClone) break;
                    }
                }

                if (!needsClone)
                {
                    clipClones[orig] = orig;
                    return orig;
                }

                var clone = Object.Instantiate(orig);
                clone.name = orig.name + "_WiVRnMV";
                foreach (var b in bindings)
                {
                    if (b.type == null || !typeof(Renderer).IsAssignableFrom(b.type)) continue;
                    var keys = AnimationUtility.GetObjectReferenceCurve(orig, b);
                    if (keys == null) continue;
                    bool curveDirty = false;
                    for (int i = 0; i < keys.Length; i++)
                    {
                        if (keys[i].value is Material m && materialMap.TryGetValue(m, out Material mapped))
                        {
                            keys[i].value = mapped;
                            curveDirty = true;
                        }
                    }
                    if (curveDirty)
                        AnimationUtility.SetObjectReferenceCurve(clone, b, keys);
                }

                registerGeneratedAsset?.Invoke(clone);
                clipClones[orig] = clone;
                updatedClipCount++;
                return clone;
            }

            // Rewrite controllers on VRCAvatarDescriptor playable layers (and any Animator on avatar)
            var ctrlClones = new Dictionary<RuntimeAnimatorController, RuntimeAnimatorController>();

            RuntimeAnimatorController RewriteController(RuntimeAnimatorController orig)
            {
                if (orig == null) return null;
                if (ctrlClones.TryGetValue(orig, out var cached))
                    return cached;

                // Wrap with AnimatorOverrideController if needed, preserving existing overrides cleanly
                bool anyClipChanged = false;
                var origClips = orig.animationClips;
                if (origClips != null)
                {
                    foreach (var c in origClips)
                    {
                        if (c != null && GetOrCloneClip(c) != c)
                            anyClipChanged = true;
                    }
                }

                if (!anyClipChanged)
                {
                    ctrlClones[orig] = orig;
                    return orig;
                }

                RuntimeAnimatorController resultCtrl;
                if (orig is AnimatorOverrideController existingAoc)
                {
                    var aocClone = Object.Instantiate(existingAoc);
                    aocClone.name = existingAoc.name + "_WiVRnMV";
                    var pairs = new List<KeyValuePair<AnimationClip, AnimationClip>>();
                    aocClone.GetOverrides(pairs);
                    for (int i = 0; i < pairs.Count; i++)
                    {
                        var effective = pairs[i].Value != null ? pairs[i].Value : pairs[i].Key;
                        var replaced = GetOrCloneClip(effective);
                        if (replaced != effective)
                            pairs[i] = new KeyValuePair<AnimationClip, AnimationClip>(pairs[i].Key, replaced);
                    }
                    aocClone.ApplyOverrides(pairs);
                    registerGeneratedAsset?.Invoke(aocClone);
                    resultCtrl = aocClone;
                }
                else
                {
                    var aoc = new AnimatorOverrideController(orig)
                    {
                        name = orig.name + "_WiVRnMV_Override"
                    };
                    var pairs = new List<KeyValuePair<AnimationClip, AnimationClip>>();
                    aoc.GetOverrides(pairs);
                    for (int i = 0; i < pairs.Count; i++)
                    {
                        var replaced = GetOrCloneClip(pairs[i].Key);
                        if (replaced != pairs[i].Key)
                            pairs[i] = new KeyValuePair<AnimationClip, AnimationClip>(pairs[i].Key, replaced);
                    }
                    aoc.ApplyOverrides(pairs);
                    registerGeneratedAsset?.Invoke(aoc);
                    resultCtrl = aoc;
                }

                ctrlClones[orig] = resultCtrl;
                return resultCtrl;
            }

            foreach (var anim in avatarRoot.GetComponentsInChildren<Animator>(true))
            {
                if (anim != null && anim.runtimeAnimatorController != null)
                    anim.runtimeAnimatorController = RewriteController(anim.runtimeAnimatorController);
            }

            foreach (var comp in avatarRoot.GetComponents<Component>())
            {
                if (comp == null || comp.GetType().Name != "VRCAvatarDescriptor")
                    continue;
                RewriteDescriptorLayerArray(comp, "baseAnimationLayers", RewriteController);
                RewriteDescriptorLayerArray(comp, "specialAnimationLayers", RewriteController);
            }

            return updatedClipCount;
        }

        private static void RewriteDescriptorLayerArray(
            Component descriptor,
            string fieldName,
            Func<RuntimeAnimatorController, RuntimeAnimatorController> rewrite)
        {
            var field = descriptor.GetType().GetField(fieldName, BindingFlags.Public | BindingFlags.Instance);
            if (field == null) return;
            if (!(field.GetValue(descriptor) is Array arr)) return;

            bool dirty = false;
            for (int i = 0; i < arr.Length; i++)
            {
                object layer = arr.GetValue(i);
                if (layer == null) continue;
                var ctrlField = layer.GetType().GetField("animatorController", BindingFlags.Public | BindingFlags.Instance);
                if (ctrlField == null) continue;
                if (ctrlField.GetValue(layer) is RuntimeAnimatorController rac && rac != null)
                {
                    var updated = rewrite(rac);
                    if (updated != rac)
                    {
                        ctrlField.SetValue(layer, updated);
                        arr.SetValue(layer, i); // struct boxing copy-back
                        dirty = true;
                    }
                }
            }
            if (dirty)
                field.SetValue(descriptor, arr);
        }

        private static void StripConfigComponents(GameObject avatarRoot)
        {
            var configs = avatarRoot.GetComponentsInChildren<WiVRnSpaceWarpAvatarConfig>(true);
            foreach (var c in configs)
            {
                if (c != null)
                    Object.DestroyImmediate(c);
            }
        }
    }
}
