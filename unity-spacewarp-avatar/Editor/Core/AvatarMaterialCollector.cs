using System;
using System.Collections.Generic;
using System.Reflection;
using UnityEditor;
using UnityEditor.Animations;
using UnityEngine;

namespace WiVRn.SpaceWarp.Avatar.Editor
{
    internal sealed class CollectedAvatarMaterials
    {
        public readonly List<Renderer> Renderers = new List<Renderer>();
        public readonly List<AnimationClip> ClipsWithMaterialSwaps = new List<AnimationClip>();
        public readonly HashSet<Material> UniqueMaterials = new HashSet<Material>();
        public readonly HashSet<Shader> UniqueShaders = new HashSet<Shader>();
    }

    /// <summary>
    /// Collects every Material and Shader reachable by a VRChat Avatar, including:
    ///   - All Renderers (SkinnedMeshRenderer, MeshRenderer, etc., including inactive outfit objects)
    ///   - All Material keyframes (PPtrCurve) inside AnimatorControllers on the Avatar AND
    ///     VRCAvatarDescriptor Playable Layers (Base/Additive/Gesture/Action/FX, accessed via reflection
    ///     so Editor.Core compiles cleanly even without VRCSDK installed).
    /// </summary>
    internal static class AvatarMaterialCollector
    {
        public static CollectedAvatarMaterials Collect(GameObject avatarRoot)
        {
            var result = new CollectedAvatarMaterials();
            if (avatarRoot == null)
                return result;

            // 1. All Renderers (active and inactive)
            avatarRoot.GetComponentsInChildren(true, result.Renderers);
            foreach (var r in result.Renderers)
            {
                if (r == null) continue;
                var mats = r.sharedMaterials;
                if (mats == null) continue;
                foreach (var m in mats)
                    AddMaterial(result, m);
            }

            // 2. All RuntimeAnimatorControllers on Animator components + VRCAvatarDescriptor playable layers
            var controllers = new HashSet<RuntimeAnimatorController>();
            foreach (var anim in avatarRoot.GetComponentsInChildren<Animator>(true))
            {
                if (anim != null && anim.runtimeAnimatorController != null)
                    controllers.Add(anim.runtimeAnimatorController);
            }
            CollectVrcDescriptorControllers(avatarRoot, controllers);

            var visitedClips = new HashSet<AnimationClip>();
            foreach (var ctrl in controllers)
                CollectClipsFromController(ctrl, visitedClips);

            foreach (var clip in visitedClips)
            {
                if (clip == null) continue;
                bool hasMatCurve = false;
                var bindings = AnimationUtility.GetObjectReferenceCurveBindings(clip);
                if (bindings != null)
                {
                    foreach (var b in bindings)
                    {
                        if (b.type == null || !typeof(Renderer).IsAssignableFrom(b.type))
                            continue;
                        var keys = AnimationUtility.GetObjectReferenceCurve(clip, b);
                        if (keys == null) continue;
                        foreach (var k in keys)
                        {
                            if (k.value is Material mat)
                            {
                                hasMatCurve = true;
                                AddMaterial(result, mat);
                            }
                        }
                    }
                }
                if (hasMatCurve)
                    result.ClipsWithMaterialSwaps.Add(clip);
            }

            return result;
        }

        private static void AddMaterial(CollectedAvatarMaterials dst, Material mat)
        {
            if (mat == null) return;
            dst.UniqueMaterials.Add(mat);
            if (mat.shader != null)
                dst.UniqueShaders.Add(mat.shader);
        }

        private static void CollectVrcDescriptorControllers(GameObject avatarRoot, HashSet<RuntimeAnimatorController> controllers)
        {
            foreach (var comp in avatarRoot.GetComponents<Component>())
            {
                if (comp == null) continue;
                Type t = comp.GetType();
                if (t.Name != "VRCAvatarDescriptor")
                    continue;

                // VRCAvatarDescriptor.baseAnimationLayers & specialAnimationLayers
                ExtractLayerArray(comp, t.GetField("baseAnimationLayers", BindingFlags.Public | BindingFlags.Instance), controllers);
                ExtractLayerArray(comp, t.GetField("specialAnimationLayers", BindingFlags.Public | BindingFlags.Instance), controllers);
            }
        }

        private static void ExtractLayerArray(object descriptor, FieldInfo arrayField, HashSet<RuntimeAnimatorController> controllers)
        {
            if (arrayField == null) return;
            if (!(arrayField.GetValue(descriptor) is Array arr)) return;

            foreach (object layer in arr)
            {
                if (layer == null) continue;
                var ctrlField = layer.GetType().GetField("animatorController", BindingFlags.Public | BindingFlags.Instance);
                if (ctrlField == null) continue;
                if (ctrlField.GetValue(layer) is RuntimeAnimatorController rac && rac != null)
                    controllers.Add(rac);
            }
        }

        private static void CollectClipsFromController(RuntimeAnimatorController rac, HashSet<AnimationClip> clips)
        {
            if (rac == null) return;
            if (rac is AnimatorOverrideController aoc)
            {
                var overrides = new List<KeyValuePair<AnimationClip, AnimationClip>>();
                aoc.GetOverrides(overrides);
                foreach (var kv in overrides)
                {
                    if (kv.Value != null) clips.Add(kv.Value);
                    else if (kv.Key != null) clips.Add(kv.Key);
                }
                if (aoc.runtimeAnimatorController != null)
                    CollectClipsFromController(aoc.runtimeAnimatorController, clips);
                return;
            }

            if (rac is AnimatorController ac)
            {
                foreach (var layer in ac.layers)
                {
                    if (layer?.stateMachine != null)
                        CollectClipsFromStateMachine(layer.stateMachine, clips, new HashSet<AnimatorStateMachine>());
                }
            }
            else if (rac.animationClips != null)
            {
                foreach (var c in rac.animationClips)
                {
                    if (c != null) clips.Add(c);
                }
            }
        }

        private static void CollectClipsFromStateMachine(
            AnimatorStateMachine sm,
            HashSet<AnimationClip> clips,
            HashSet<AnimatorStateMachine> visited)
        {
            if (sm == null || !visited.Add(sm)) return;
            foreach (var childState in sm.states)
                CollectClipsFromMotion(childState.state?.motion, clips, new HashSet<Motion>());
            foreach (var sub in sm.stateMachines)
                CollectClipsFromStateMachine(sub.stateMachine, clips, visited);
        }

        private static void CollectClipsFromMotion(Motion motion, HashSet<AnimationClip> clips, HashSet<Motion> visited)
        {
            if (motion == null || !visited.Add(motion)) return;
            if (motion is AnimationClip clip)
            {
                clips.Add(clip);
            }
            else if (motion is BlendTree bt)
            {
                foreach (var child in bt.children)
                    CollectClipsFromMotion(child.motion, clips, visited);
            }
        }
    }
}
