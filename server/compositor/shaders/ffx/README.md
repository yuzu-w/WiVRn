# FidelityFX optical flow shaders (Stage 4b)

Source: AMD FidelityFX SDK, commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`

- `gpu/ffx_*.h`: `Kits/FidelityFX/api/internal/gpu/`
- `gpu/spd/ffx_spd.h`: `Kits/FidelityFX/framegeneration/fsr3/include/gpu/spd/`
- `gpu/opticalflow/*.h`: `Kits/FidelityFX/framegeneration/fsr3/include/gpu/opticalflow/`
- `ffx_opticalflow_*_pass.hlsl`: `Kits/FidelityFX/framegeneration/fsr3/internal/shaders/`

The SDK's `prepare_luma` pass is replaced by `../flow_luma.comp`.

Local modifications (marked `WiVRn` or `[[spv::format_*]]`), all in
`gpu/opticalflow/ffx_opticalflow_callbacks_hlsl.h`:

- the `ffx_core.h` include path is flattened;
- storage images carry `[[spv::format_*]]` attributes so glslang emits the
  real formats (`r8ui`, `rg16i`, `r32ui`, `r32f`) instead of 32-bit ones.

They are compiled with glslang's HLSL front end (see `cmake/CompileGLSL.cmake`):
`-D -e CS --stb 16 --sib 32 -DFFX_GPU=1 -DFFX_HLSL=1`, i.e. constant buffers
`b#` are bound at `#`, SRVs `t#` at `16 + #` and UAVs `u#` at `32 + #`.
The dispatch sequence is ported in `../../residual_flow.cpp`.
