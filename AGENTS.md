# nane engineering contract

This contract applies throughout the engine. Read it before editing source, shaders, build logic or benchmarks. MUST identifies a requirement. SHOULD identifies a default that needs a measured or technically demonstrated reason to change.

## Platform and layout

Build, run and profile Windows x64 natively. Linux x86-64 supports native Release builds with GCC and Vulkan 1.3. Use C++23, Vulkan 1.3, SDL3, volk, VMA, GLM, GLSL/SPIR-V, MSVC, CMake and Ninja. Use an ext4 checkout for Linux builds in WSL2 and native MSVC for Windows checks.

The supported build trees are `build/windows-release`, `build/windows-debug`, `build/windows-asan` and `build/linux-release`. Keep CMake and Ninja manifests in the corresponding tree. Keep normal target executables, libraries, symbols and required resources in its `bin/`. Use a unique directory under `%TEMP%` for logs, playtest projects, screenshots, benchmark JSON, A/B binaries and trial packages. Launch tools from that directory if they write to the working directory. Inspect existing contents before running tools with a fixed output directory.

- `src/renderer.hpp` defines the host-facing renderer. `src/application.*` owns the SDL lifecycle, main loop and CLI orchestration.
- `plugins/render_vulkan/` owns the Vulkan device, swapchain, frame contexts, GPU buffers, resources, pipelines, submission and timings.
- `modules/scene/performance_metrics.cpp` owns bounded metrics and benchmark output. `shaders/` contains GLSL and `shaders/spv/` contains runtime binaries.
- `modules/`, `plugins/` provide engine services and rendering backends. See [Modules](docs/ENGINE_MODULES.md).
- `scripts/` contains native Windows workflows. `tests/` covers CPU-side contracts. The three representative renderer workloads are `scene`, `instancing` and `gpu-saturation`.

## Reusable engine features

Before design, during implementation and before delivery, check the existing common path and verify the following.

- MUST keep game names, object selection, tuning, limits chosen for gameplay, asset paths, project settings and their persistence in the project. Expose capabilities, hardware limits and reusable data interfaces in the engine. A different project must be able to use the same feature without editing engine code or shaders.
- MUST make editor panels and tabs extensible through the plugin interface. Editing an ordinary light, choosing shadow casters or tuning a project's settings must not require rebuilding the engine or shaders. Preserve this contract when adding new panels.
- MUST separate immutable and changing work. Cache reusable shadow data, update affected regions when lights or casters change, and handle removal, reordering, resource recreation and frames in flight. Check scaling with multiple lights, dynamic objects and camera movement. When measuring, compare equal quality as well as the user's chosen settings.
- Permanent user prohibitions carry across threads in their stated scope. Read the project contract before working and keep one-off engine permissions scoped to the authorized feature.

## Engineering priorities

Memory safety and Vulkan correctness take precedence, followed by valid results and measurements, synchronization costs, CPU latency, GPU throughput, scaling, maintainability and visual quality. A confirmed CPU/GPU allocation leak, live OS handle, thread leak, data race, bounds violation, dangling reference, double destruction or validation lifetime error blocks release.

Every change must leave the supported configurations buildable. Use optional hardware features only after checking properties, limits and availability. Provide a working fallback or a specific diagnostic. Report measurements with their configuration, bottleneck and tradeoffs. Distinguish measured performance from proposed optimizations.

## Ownership, memory and failure paths

- Application code must use automatic storage, standard containers, `unique_ptr` with a suitable deleter, or move-only RAII. Raw owning pointers, manual allocation and manual deletion are prohibited. Wrap acquired Vulkan, VMA, SDL and OS handles immediately. Initialize handles to an empty state, make release idempotent and destroy dependencies in reverse order. Partial initialization must unwind safely.
- Use references for required dependencies. Mark nullable or reseatable non-owning fields as observers and document the owner. Confine raw arguments to the C API boundary. Encapsulate mapped pointers in buffer or ring wrappers. Avoid returning raw ownership. Prefer move-only messages or stable registry handles for cross-thread transfer. Shared ownership outside the hot path requires a documented lifetime and acceptable measured atomic cost.
- Check count, size, stride, offset and alignment arithmetic before allocation, copy or dispatch. Validate external indices and assert internal bounds in Debug. Ensure owners outlive spans, string views and asynchronous jobs.
- Limit persistently mapped writes to their owned frame/ring region. Respect non-coherent atom sizes, flush and invalidate ranges. A CPU write must wait until the GPU has released that region. Retire GPU resources after their last submission, preferably by fence or timeline value.
- Handle failure, resize, device loss and shutdown through the same ownership rules. Bound caches, pools and arenas, define their reset point and track high-water usage.

## Frame loop and Vulkan

- Keep two frames in flight with owned per-frame command pools, buffers, fences, semaphores and descriptors. Reuse resources only after the owning frame completes. Never update descriptors that the GPU can still read. Check every fallible Vulkan result and name the operation and result on failure.
- Use Vulkan 1.3 dynamic rendering, synchronization2, precise producer/consumer barriers, `vkQueueSubmit2`, pipeline caching and prewarming. Select layouts and ownership transfers from actual resource use. Exclusive resources crossing queue families require an ownership transfer. Ensure depth aspect, format, projection, winding and culling agree.
- Check required features before creating the device. Give primary Vulkan objects debug names. Handle resize, zero-sized/minimized windows and out-of-date or suboptimal presentation without recreating the entire device. Live 3D viewports prefer IMMEDIATE, then MAILBOX, then FIFO and have no artificial frame cap. UI-only windows use FIFO and wait for input or scheduled UI updates. A detached panel must let the scene continue rendering while its swapchain is busy. Record the actual present mode.
- Steady-state rendering must avoid heap allocations, filesystem I/O, per-frame logs, Vulkan object creation, shared pointers and global locks. Reuse frame data and command buffers. Keep static vertices, indices and instance records device-local. Upload in batches through staging and persistently mapped rings.
- Batch compatible draws. Consume timestamp queries and readbacks after the relevant fence, as late as possible. Avoid forced query waits. Reserve device-wide idle for shutdown or rare complete reconfiguration when finer synchronization cannot work. Document any broad barrier or queue idle.
- Scale through GPU visibility, LOD, compaction and counted indirect drawing when the workload benefits. Use descriptor indexing, device address, async queues, graph-driven lifetime and aliasing where measured. Check support and benchmark optional mesh shaders, descriptor buffers, graphics pipeline libraries, shader objects and device-generated commands against a fallback. Keep the small benchmark focused on its requested workload.

## Threads and command recording

Use a persistent worker pool sized from CPU topology, leaving capacity for the main/submission thread. Measure the job-size threshold. Keep the small-scene path direct. Avoid oversubscription, tiny secondary buffers and dispatch overhead greater than the work.

Pass immutable frame packets or disjoint per-frame regions. Prefer contiguous data, bounded per-thread arenas, minimal indirection and cache-line separation for frequently written independent state. Give each mutable object an explicit owner. Bound queues and use condition variables or semaphores when idle. Lock-free algorithms need justified memory ordering and a measured benefit. Profile before using bounded spinning.

Each Vulkan queue needs a single submission owner or explicit narrow serialization. Share no command pool between concurrent recorders. Use per-thread/per-frame pools and secondary buffers or parallel draw packets, then assemble chunks in stable order. Move shader processing, asset decode, upload planning and pipeline preparation off the first-use path where feasible.

## C++ interfaces

Prefer concrete value types and composition. Owning types are move-only. Destructors must be noexcept. Use explicit result types such as `std::expected` for recoverable initialization failure. Apply `noexcept` only where the implementation guarantees it. Avoid RTTI, virtual dispatch and exceptions in hot paths. Keep expensive work visible in the interface. Avoid mutable global singletons. Comments should explain invariants, synchronization or the reason for a design.

## Native checks and performance measurements

```bat
scripts\configure_windows.cmd Debug
scripts\build_windows.cmd Debug
scripts\configure_windows.cmd Release
scripts\build_windows.cmd Release
scripts\configure_windows.cmd ASan
scripts\build_windows.cmd ASan
```

ASan uses MSVC AddressSanitizer with RelWithDebInfo. The build script runs CTest with the x64 MSVC environment active. For standalone ASan test runs, use the x64 Native Tools Command Prompt so Windows can locate the matching MSVC sanitizer runtime. After a shader change, rebuild the matching runtime binaries with `scripts/compile_shaders_windows.ps1` and validate them with `spirv-val` for Vulkan 1.3 / SPIR-V 1.5. Keep sources and matching binaries together.

Use Debug validation with `VK_LAYER_KHRONOS_validation`, object names, and synchronization/lifetime checks for relevant changes. Check shutdown resource counters and VMA statistics on a nonzero balance. Exercise repeated startup, shutdown, resize and mode switches where affected. Windows ASan and resource counters are the memory gate. Dr. Memory can supplement them. Report unavailable tools or skipped checks explicitly.

Use MSVC /W4. Use the opt-in Windows analysis targets for clang-tidy and MSVC analysis when applicable. Check analyzer, bugprone, performance, concurrency, ownership, bounds and lifetime diagnostics. New high-confidence findings block completion. Document a specific false positive next to any suppression.

For performance work, record GPU, driver, build, resolution, present mode, workload, power/clocks and competing processes. Warm up, then capture at least three comparable runs before and after. Compare medians and spread for average FPS, 1% low, CPU frame/fence/acquire/record/submit/present and GPU pass timings. Use GPU counters in RGP, PIX or Nsight for GPU limits, and a CPU profiler and allocation counters for CPU limits. Investigate regressions over roughly 3%. Justify any accepted cost. Keep work, build type and presentation mode identical. Base claims on the measured hardware.

```bat
scripts\run_windows.cmd --benchmark --warmup 5 --duration 15 --present immediate --no-validation
```

## Projects, imports and cleanup

Keep games outside the engine checkout. Derive asset paths from each game directory. Nain Launcher owns the project list and installation catalog. Its default project registry is `%LOCALAPPDATA%\nane\launcher\project_registry.json`. Use `--registry <file>` or `NANE_PROJECT_REGISTRY` to open an existing registry.

Keep original Unreal content in its Unreal project. Keep lightweight game-specific export scripts in the game's `tools/`, and cooked models, textures, materials and scenes in its `assets/`. Retain any runtime input required by the loader regardless of extension. For a one-off export, set `NANE_IMPORT_WORK` to a unique temp directory before launching Unreal or cook. Verify the cooked game with that workspace disconnected. Keep the shared engine tool cache limited to engine dependencies, build tools and profilers.

Record initial workspace and build output state. Check version-control status and diff when a repository exists. Preserve other people's edits. Inspect ignored and untracked data before cleanup. Use try/finally for temporary output, stop owned processes, close files, preserve requested deliverables and remove only verified task-owned paths. Treat junctions and symlinks as links and verify their resolved destinations before any recursive operation. Avoid bulk Git cleanup. Preserve local assets and projects. Review the final root, touched build tree, bin and temp directory, and report any locked artifact by exact path. Commits and pushes require an explicit request.

Every agent MUST permanently remove its own verified temporary files without sending them to the Recycle Bin or Trash. This includes trial Ship packages, copied projects, test fixtures, release staging, comparison runs and temporary WSL builds. Clean up on success and failure, and finish interrupted cleanup when resuming. Verify that the owned paths are gone. Retry transient locks and report any remaining path and error. Never empty the user's Recycle Bin or Trash as part of routine cleanup. Preserve shared caches, normal build trees and requested deliverables.

## Completion

Review memory lifetime, thread ownership and GPU synchronization. Build the affected Windows configurations, run CTest, relevant validation, sanitizer and analyzer checks, and controlled A/B measurements for performance changes. Verify documentation and controls through their public entry points. Inspect the final changes and report results, limits and unverified gates.
