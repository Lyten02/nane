# Vulkan compute benchmarks

The graphics queue records the frame's compute and rendering passes in a
single command buffer. GPU skinning precedes TressFX. The cloud cache is
updated before voxel lighting, which produces radiance mip levels and probes
for scene rendering. The frame fence protects command buffer reuse.

For the optional `nane_groom_benchmark` target, `NANE_BENCH_RELIGHT=1`
enables animated sunlight, voxel GI and clustered local lights.
`NANE_BENCH_CLOUD_BAKE=1` additionally varies cloud cover and implies
relighting. It loads the trusted standard providers from the executable's
`plugins` directory and requires the gameplay host, weather and clouds.
These are stress tests. Each sun edit makes lighting due
even when frame rate exceeds the configured 120 Hz. Use the measured
radiance and cloud bake counts in the JSON to compare work between
runs, excluding warmup and capture. Use `NANE_TRESSFX_FIXED_STEP=1` and
`NANE_PROFILE_HAIR=1` for repeatable input and guide timings.

Other independent checks include `NANE_HIZ_BATCH=0` for per-level Hi-Z,
`NANE_TASK_SHADERS=0` for the mesh path without a task stage and
`NANE_STATIC_BATCHES=0` or `1` to disable or force compatible draw groups.
