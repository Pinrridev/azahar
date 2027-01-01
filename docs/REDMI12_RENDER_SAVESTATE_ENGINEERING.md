# Redmi 12 Render Reconstruction and Fast Save-State Engineering

Target branch: `redmi12-render-savestate`
Base: `retroid-mali`
Target device: Xiaomi Redmi 12 4G, MediaTek Helio G88 (2x Cortex-A75 + 6x Cortex-A55), Mali-G52 MC2, Android 13.
Primary workload: The Legend of Zelda: Majora's Mask 3D, prioritizing stable native 30 FPS and high perceived image quality.

## Non-negotiable constraints

- Do not silently lower the selected quality or internal-resolution mode.
- Do not use frame skipping, arbitrary sleeps, CPU affinity/frequency forcing, unsafe Vulkan synchronization, or unbounded caches.
- Keep the original/native 3x rendering path available.
- Do not stop logical updates for the secondary screen.
- Keep risky or image-correctness-changing optimizations opt-in until validated.
- Do not claim performance gains from pixel-count arithmetic alone; confirm image quality and device behavior.
- Keep changes scoped to the Redmi 12 profile where device-specific behavior is required. Do not introduce broad device heuristics without a demonstrated need.

## Phase 0 — Verified source map

- Settings and resolution policy: `src/common/settings.{h,cpp}`, `src/video_core/rasterizer_cache/`, Android JNI configuration under `src/android/app/src/main/jni/`, and Android settings UI under `src/android/app/src/main/java/`.
- Vulkan format usage and surface allocation: `src/video_core/renderer_vulkan/vk_instance.cpp` and `vk_texture_runtime.cpp`; shadow storage descriptors are selected dynamically in `vk_rasterizer.cpp`.
- Save/load request safe point: `src/core/core.cpp`; serialization lifecycle and host-resource reconstruction: `System::serialize()` in the same file.
- Save-state header, compression, and file I/O: `src/core/savestate.cpp`; shared Zstandard framing/decompression: `src/common/zstd_compression.{h,cpp}`.
- Tests are registered in `src/tests/CMakeLists.txt`; Android packaging/build is defined by `.ci/android.sh` and `.github/workflows/build.yml`.

The `retroid-mali` base already includes fractional internal resolution, independent bottom-screen resolution, and opt-in shader/performance settings. The Vulkan format trait table adds storage usage to RGBA8 surfaces when supported, and shadow read/write paths bind those surfaces dynamically. Narrowing that usage requires addressing surface allocation and lifetime, not just deleting the usage flag. No new reconstruction path or Redmi-only default is present in the inspected source.

## Workstream A — GPU-load reduction with reconstruction

### Intended user-facing modes

1. **Native 3x**: render the primary screen at native 3x internal resolution, with no reconstruction. This is the quality reference and fallback.
2. **Reconstructed 3x**: render at 1.5x and reconstruct/upscale to the 3x presentation target. This is the initial candidate for the quality/performance balance.
3. **Lightweight 2x-to-3x**: render at 1x or 2x according to the selected preset and upscale to the 3x presentation target. This must remain explicitly selectable, not silently enabled.
4. **Secondary screen**: independent resolution control, never below 1.5x in the Redmi 12 profile. It may use a cheaper reconstruction/filter path than the primary screen.

The mapping must be explicit and accurately named in settings. Examples:
- Primary 1x render -> 2x presentation.
- Primary 1.5x render -> 3x presentation.
- Primary 2x render -> 3x presentation.
- Secondary screen -> independently selected 1.5x minimum, then scale to its final display rectangle.

Do not confuse internal render scale with output/presentation scale. The UI must show both values.

### Implementation requirements

- Trace the full PICA framebuffer/render-target path, screen composition, layout, filtering, and Android/Vulkan presentation before changing code.
- Confirm that the reconstruction stage operates on the intended screen image and does not accidentally upscale UI or combine the two 3DS screens incorrectly.
- Prefer a low-cost spatial reconstruction filter suitable for Mali-G52. Compare a lightweight edge-aware filter against a simple high-quality scaler; do not assume FSR1 is automatically the best choice.
- Preserve aspect ratio, integer/ fractional scale behavior, pixel-art/UI legibility, alpha behavior, color space, and existing screen layout.
- Avoid temporal reconstruction in the first implementation: motion vectors are not currently established, and ghosting/history invalidation would add substantial risk.
- Avoid extra full-resolution intermediate render targets where possible. Reuse resources only when Vulkan lifetime and synchronization rules permit.
- Secondary-screen lower quality must remain clean: no obvious ringing, severe blur, broken text, or unstable scaling. Minimum 1.5x is a hard floor for this profile.
- Do not reduce emulated rendering/update cadence when a screen is not visible.

### GPU resource audit

Inspect every Vulkan image usage and shader access before changing usage flags:
- In particular, audit broad use of `VK_IMAGE_USAGE_STORAGE_BIT` for RGBA8 surfaces. Keep storage usage only where a real storage-image path requires it (including shadow rendering paths).
- Verify image views, format feature support, barriers, render-pass compatibility, and fallback behavior.
- Do not infer AFBC behavior or claim a compression improvement without device evidence.
- Review render-target allocation, multisample paths, resolve/blit operations, texture upload staging, and transient allocations for redundant work.
- Preserve correctness on non-target builds; guard Redmi-specific policy rather than breaking shared renderer behavior.

## Workstream B — Fast State Engine

### Current source findings to preserve as investigation anchors

- `System::serialize()` in `src/core/core.cpp` currently performs `Shutdown(true)` followed by `Init(*m_emu_window, m_secondary_window, mem_mode, num_cores)` during archive loading, then deserializes timing, CPU, services, memory, kernel, and GPU state. It also reconnects GPU callbacks and reapplies per-program settings.
- This means load is not merely file I/O: it reconstructs core subsystems and can trigger Android window/renderer lifecycle work. Do not remove Shutdown/Init or retain renderer/device objects without a complete dependency and lifetime analysis.
- `System::SaveState()` in `src/core/savestate.cpp` serializes to an `ostringstream`, materializes a string, compresses it, then writes the final file synchronously.
- The regular `SaveState()` path previously omitted `build_version`; both file and buffer headers now share one initializer.
- File loading now checks the file/header size before subtracting or allocating, and both file and buffer loads apply a 512 MiB compressed/decompressed limit before decompression. The bounded Zstandard path rejects truncated/corrupt frames before archive deserialization.
- Buffer loading now uses the same title/build compatibility check as file loading while continuing to allow a revision mismatch for the same build version.
- File saves now flush a temporary file and replace the destination only after the expected output size is present, preserving the prior slot on failures before replacement.

### Save path

1. Establish a consistent serialization snapshot at a safe emulation-thread boundary. Do not serialize mutable emulator state concurrently from an arbitrary worker.
2. Once a self-contained snapshot buffer exists, resume emulation and move compression plus disk I/O to a bounded background worker.
3. Avoid unnecessary full-buffer copies; use a bounded writer/buffer strategy compatible with the archive library.
4. Use a fast Zstandard level only after confirming compatibility and acceptable size.
5. Write to a temporary file, flush/close, validate the completed output, then atomically replace the destination where the platform supports it. Preserve the previous valid save if the new write fails.
6. Bound snapshot memory and worker queue depth. Do not allow repeated quick-save requests to accumulate unbounded buffers.

### Load path

1. Read the file, validate header/metadata, enforce compressed and decompressed size limits, decompress, and validate archive framing before requesting a load on the emulation thread.
2. Keep all mutation of live emulator state on the required safe thread.
3. Separate file I/O/decompression latency from subsystem reconstruction latency in the design.
4. Analyze the smallest safe way to preserve host resources (Android window, Vulkan instance/device, renderer) while rebuilding emulated state. Produce a dependency map first.
5. Only reuse a host resource if its ownership, callbacks, queues, command buffers, image lifetimes, and device synchronization remain valid across state restoration.
6. On any preflight validation failure, leave the running game untouched. Do not promise rollback after partially mutating deserialization unless a real transactional mechanism exists.

### Compatibility and integrity

- Correctly write `build_version` in all save-state creation paths.
- Distinguish same-build revision mismatch from incompatible build/schema.
- Preserve older compatible save states where possible; document any intentional incompatibility.
- Validate file magic, game/title ID, movie ID, header fields, compressed length, decompressed length, Zstandard integrity, and archive structure.
- Reject malformed or oversized input before large allocation.
- Keep the previous valid slot intact if saving fails.
- Add focused tests for truncated header, truncated payload, corrupt Zstd data, excessive declared/actual size, wrong title ID, build mismatch, revision mismatch, and successful round trip.

## Workstream C — Redmi 12 CPU scheduling and uploads

- Review pipeline/shader worker counts against the Helio G88's heterogeneous 2x A75 + 6x A55 layout.
- Do not assume worker count is the primary stutter cause. Avoid arbitrary reductions; use a small bounded Redmi-specific default only if source analysis and a focused A/B test support it.
- Do not add CPU affinity or frequency controls.
- Review texture decode/upload staging and synchronization for avoidable waits and duplicate copies.
- Avoid expanding caches or memory pools without hard limits and clear ownership.

## Suggested ownership split

- **Primary implementation agent (Copilot or coding agent):** implement Workstream A (screen scaling/reconstruction and independent secondary-screen quality) in a dedicated commit/PR. Do not edit save-state files in the same PR.
- **Second implementation agent:** investigate and implement the bounded save-state file pipeline and metadata/integrity fixes in a separate PR. It must not redesign `System::serialize()` host-resource lifecycle without first documenting the dependency graph and receiving review.
- **Integrator/reviewer:** inspect both diffs for conflicts in settings, framebuffer composition, Android lifecycle, and build configuration; run focused tests and Android build CI.

If Copilot cannot access the branch or cannot run Android CI, do not claim that it has completed work. Keep the work split into reviewable PRs.

## Acceptance criteria

### Rendering
- Native 3x output remains available and unchanged as a reference path.
- Reconstructed modes display their actual internal and output scales.
- Primary 1.5x -> 3x and secondary >=1.5x work without layout, aspect, UI, or color regressions.
- No Vulkan validation errors, device loss, stale frames, or synchronization hazards.
- Focused visual comparison includes text/UI, fine geometry, edges, motion, and screen transitions.
- Android build succeeds for the target configuration.

### Save states
- Save/load round trips preserve game state.
- Corrupt or incompatible files fail before live state mutation whenever possible.
- Save writes are atomic or safely recoverable, preserving the previous valid file.
- Compression and file I/O do not block the emulation thread after the consistent snapshot has been captured.
- Load preflight runs off-thread; deserialization remains on a safe thread.
- Android load no longer unnecessarily tears down host resources if, and only if, the lifecycle analysis proves reuse safe.
- No unbounded memory growth or queued snapshots.

## Required reporting

For each PR, report:
- exact files changed and why;
- design choices and rejected unsafe alternatives;
- focused tests run and results;
- Android CI result and artifact link if produced;
- remaining limitations, especially whether load still requires renderer/system reconstruction.

Do not submit a broad diagnostics framework or spend time collecting long benchmark sessions. Use focused correctness tests and short A/B visual/performance checks only where they decide between plausible implementations.
