# AdrenoMetal

Legacy Metal frontend through `UniXNU/metal2vulkan` and Turnip. The [NativeMetal V2 device tests](../../docs/device-tests/native-metal-v2-addon.md) use a separate addon.

## Translator and runtime

The companion core's `scripts/data/gpu-metal-vulkan-inputs.json` pins the `development` branch of `UniXNU/metal2vulkan` at `87a869f7fc4b73265d4812c40d8cccb6a83c7b17`. The original snapshot also references a local merge (`28b527f39`) and the upstream `steelbrain/metal2vulkan` baseline `89fb4207967f7a354d3ae96b9d5f09d3ba852ad4`.

The five UniXNU runtime and translator changes are maintained directly in `UniXNU/metal2vulkan` rather than as carried files under `bridge/patches/`:

- Nonpresenting Vulkan instance creation without surface or swapchain requirements for native scanout.
- Deferred native display scheduling after the final driver submission so display fence capture includes the current frame.
- Read-only host-memory buffer imports.
- Zero-copy in-place linear textures (with `VK_EXT_attachment_feedback_loop_layout`) over imported host memory.
- Entry-return floor tail guard across translator shader stages.

The consumer series is replayed exactly over the integration pin. Patch 0089
keeps only the extended-header boundary check and its regressions; upstream owns
the legacy format 2.2 parser. Patch 0097 integrates the new stencil bit draws with
the command-buffer state cache, preserves the new barrier categories, and updates
consumer diagnostics, public signatures and submission fixtures. The effective
semantics version is 2310; artifact format 599 and runtime version 2551 follow
upstream. Runtime build identity separates the rebuilt cache from older packages.

## Render worker scheduling

The render server installs user-interactive host QoS on its runtime workers before
opening the device returns. Submission, completion, pool allocation and retirement
therefore run in the compositor's scheduling class. Other clients retain the host
default. The C bridge offers `nmb_device_open_with_worker_start` for a process-lifetime,
thread-safe callback; ordinary `nmb_device_open` preserves its existing behavior.
The callback runs once per device worker, before ready notification and first work.
Compiler and cache helper threads retain their own scheduling policy. The Darwin
fence watcher inherits the requesting completion thread's QoS and relative priority.

After the encoder adopts CoreAnimation's scheduling policy, it transfers that
policy to the four runtime workers as well. A QoS request alone leaves these
workers below the encoder's fixed-priority or time-constraint scheduling class.
The process owns a bounded set of Mach thread rights, retries a failed policy
application, and replaces dead rights after a failed device open. Thread policy
changes occur once after the reference becomes available; the Rust bridge and
cache identity remain unchanged. `bridge/render_worker_scheduling_host.cpp`
covers late registration, retry, dead workers, duplicate rights and the bound.

## Bridge architecture

The Uke consumer patches accept metallib containers whose metadata begins
directly after the function table, without an extended-header tag list. Section
offsets bound an existing extended header, while metadata and bitcode hash
validation remain in place. The parser regression covers both metadata size
conventions, a missing header, a truncated header and corrupted bitcode.

Both buffer/texture blit selectors with `options:MTLBlitOptionNone` enter the
same validated copy path as their no-options forms. Unity uses the options
selector for dynamic glyph atlas uploads. Unsupported aspect/layout options
refuse the affected command instead of returning through a void no-op.

Indirect buffer and texture declarations, heap declarations, encoder barriers, concurrent compute and queue enqueueing use the runtime public APIs. Commands retain both Objective-C resource owners and consumer placement leases until real GPU completion. Native IOSurface writes are marked across render attachments, resolves, blits and shader-write bindings; ordinary commands keep upstream scheduling behavior.

AdrenoMetal owns descriptor-index grants, heap and buffer placement leases, bounded completion waits, pooled private storage for memoryless descriptors, and compute-based two-plane YCbCr IOSurface conversion with seed-tracked refresh. Commands retain consumer ownership tokens through GPU retirement. Texture views retain backing leases separately from descriptor indices.

On iPadOS, NV12/P010 video imports use a weak mapping cache in both clients and the render server. A cached mapping retains its IOSurface without marking it in use. Compositing commands and asynchronous YCbCr conversions hold separate use counts until GPU completion; conversion failure paths balance their counts before releasing the source mapping. This lets a frame pool recycle completed surfaces while Core Animation retains cached textures.

`python3 tools/test-video-surface-cache.py` executes the actual import and cache-hit code on Linux and rejects the previous client strong-cache and render-server use-count behavior. `rustc --edition 2024 --test bridge/NativeMetalSurfaceUse.rs` tests conversion ownership across completion, early failure, rejected callbacks and concurrent retirements.

Binary archives and the read-only system cache populate the runtime cache directory, isolated by runtime build identity. Imports preserve the generation lock, byte accounting and version record. A system-cache writer publishes readable files; ordinary applications create no publication worker. Pipeline creation and cache decoding remain runtime operations.

## Uncommitted command buffers

The bridge removes a runtime queue reservation when the frontend releases an
enqueued command buffer without committing it. Otherwise the FIFO's reference
keeps that command and its bounded queue slot alive, blocking later submissions.
Committed buffers keep their ordering and callbacks. Runtime patch 0090 tests
128 reservation/release cycles and a committed follower behind a discarded head.
The Uke Genshin fix candidate is awaiting hardware qualification.

## Separate depth and stencil attachments

The bridge maps separate 32-bit depth and 8-bit stencil attachments to a shared
D32S8 scratch image per queue. GPU buffer/plane copies load the source planes and
store the rounded render area back to the original textures. Pipeline formats
and sampled attachment aliases use the packed image. Scratch ownership lasts
through completion, and a two-entry cache bounds idle allocations.
Copies are pruned per aspect using Load/Store actions. Clear and DontCare load
only the area outside the rounded render band; Store DontCare omits writeback.
Adjacent passes in one command buffer retain the packed image for the same
owned texture pair and subresources. Other render targets, blit/compute encoders,
events and commit materialize pending writes. Imported, buffer-backed and heap
textures do not retain dirty data between passes. Source textures and descriptor
indices stay alive until materialization and GPU retirement.
`NATIVE_METAL_DS_PRUNE=0` and `NATIVE_METAL_DS_CONTINUE=0` select the reference
paths at process start. `nmb_command_buffer_depth_stencil_stats` returns three
u64 counters: plane-copy commands, copied payload bytes and reused passes.
A depth/stencil attachment sampled during its pass uses a GPU shadow of the
latest rendered contents. Shadow copies split depth and stencil aspects into
separate Vulkan regions and refresh after a barrier. Single-sample, non-layered
passes without resolves are supported. Other shapes
return an explicit error. The ignored Vulkan test in `NativeMetalDepthStencil.rs`
checks plane values, Load/Clear/Store, untouched pixels outside the render band,
actual drawing and a stencil aspect view; run it with a CPU ICD or GPU.

Runtime patch 0093 adds opt-in native depth/stencil attachment feedback. It
sets image usage, pipeline flags or dynamic aspects, both attachment layouts and
full render-boundary ordering for depth/stencil reads. The default remains GPU
shadows. `m2v-ds-feedback=1` maps to `NATIVE_METAL_DS_FEEDBACK=1` at device
creation; `m2v-ds-prune=0` and `m2v-ds-continue=0` select reference copies.
`test-adreno-depth-stencil-compare.py` alternates shadow, native dynamic and
native static paths, checks depth and unsigned stencil reads before/after writes,
compares full color-buffer SHA-256 and records shadow traffic and ICD timestamps.
Turnip may disable GMEM for sampled feedback; qualify Uke frame times before
changing the default.

Runtime patch 0091 restricts unknown usage on block-compressed textures to
sampling and format views. Unity also explicitly requests ShaderRead | RenderTarget
for ordinary ASTC assets; the bridge preserves that Metal metadata and allocates
the compressed sampling image without an unusable attachment flag. Actual render
attachment use remains refused. GPU tests cover block-byte round trips and refusal
of real attachment use.

## Validation

Command-buffer callback state uses a private mutex. Consumers can hold the
command buffer's Objective-C monitor while waiting for scheduling or completion;
callbacks run outside the private mutex. The scheduling flag is atomic because
status queries read it concurrently with callback delivery.

`python3 tools/test-command-buffer-monitor.py` executes the actual `didSchedule`
method on Linux with libobjc and small array/dispatch peers. It covers a caller-held
monitor with and without a scheduled handler, and callback reentry into the
private mutex. `--source FILE` runs the same reproducer against an older frontend.
The Metal host suite's `scheduled_host.mm` also covers caller-held monitors for
successful and refused command buffers with and without scheduled handlers.

Host regression tests cover descriptor-index exhaustion and retirement, completion timeouts, concurrent cache imports, cache ownership checks, heap placement, indirect declarations, texture views and heap retention behind an unsignaled event.

`python3 tools/test-blit-options.py` executes the actual options methods with
Linux/libobjc recording peers, checking both directions, all copy-layout fields
and unsupported-option refusal. The Metal interface suite tests an offset,
row-padded A8 subregion round trip and untouched bytes outside it.

End-to-end macOS 27.3 (`26C5035r`) rendering, live window dragging, zero-copy host-import linear textures and fault-free SMMU/GPU execution have been validated on `sheng` (Adreno 740).

A comparison package can carry the read-only `NativeAdrenoMetal.ds-feedback` marker beside the bundle to enable native feedback with the same executable and kernel arguments; Uke already uses 999 command-line bytes.

## Shared depth/stencil storage

Owned private, single-level, single-layer, single-sample D32 and S8 render targets
can defer their physical placement. Their first paired pass chooses one D32S8
image with separate logical aspect views; metadata queries and command retention
leave placement deferred. Initial Load and partial Clear preserve the runtime's
zero-initialized untouched pixels. Later render, sampling, blit and submissions
use this image directly. Native feedback also removes attachment-read shadows.

First GPU use, public view or argument-buffer export fixes a placement for that
allocation. Existing independent placements, changed partners, heaps and imports
use the plane-copy fallback. This keeps descriptor identities and submission
order stable. Depth-only/stencil-only pipelines cache the physical-format variant;
commands retain its descriptor grants and the exact aspect-view owners.
Runtime patch 0094 provides a D32 logical aspect over the combined Vulkan format
and canonicalizes paired attachment views of the same image/subresource.

`m2v-ds-shared=0` or the read-only sibling marker
`NativeAdrenoMetal.ds-shared-disabled` selects the prior path. Run
`scripts/test-adreno-shared-depth-stencil.py --output build/shared-ds-tests` from
UniXNU after preparing the bridge manifest. With a Vulkan ICD it checks exact
aspect/color values, zero compatibility copies across submissions, original
fallbacks, view identity and reverse command-buffer submission. Its fixed
16-pass/4-submission workload compares the prior path, shared logical attachments
and ordinary combined attachments; both direct paths have zero plane copies.

Comparison flag files are value-based: `1` enables the named switch, `0` disables it. Addon packages must list both states explicitly because staging preserves unlisted Data files. The shared-storage package writes `ds-shared-disabled=0`; its reference writes `1`.


## Native split depth/stencil prototype

Runtime patch 0095 negotiates `tuCheckNativeSplitDSV1` and
`tuCmdBeginNativeSplitDSV1` through the bundled driver's device dispatcher.
The opt-in `m2v-ds-native=1` or value-based sibling flag
`NativeAdrenoMetal.ds-native` enables this ABI. Ordinary Vulkan rendering retains
its same-view contract. Without both functions or a supported pair, the existing
compatibility path remains active.

ABI v1 accepts independent optimal tiled D32 and S8 images on Adreno 7xx,
single-sample 2D views of one mip/layer, equal dimensions and no resolve or
advanced rendering flags. Each source keeps its sampling descriptors and memory.
The driver records non-owning command-lifetime pair metadata, with depth LRZ/UBWC
from the depth image and stencil geometry from the stencil view. Clear and GMEM
load/store paths select the correct plane; runtime barriers, manifest and
retirement track both images. Pass fusion is disabled for the private pair until
its separate contract is qualified. This does not globally force sysmem or disable
LRZ/UBWC.

The experimental package may enable `NativeAdrenoMetal.ds-native-probe=1` for a
one-time qualification at Genshin device creation. It first writes the source
textures independently, directly renders the pair, samples before/after a depth
write, swaps stencil partners and verifies exact D32/S8 bytes and colors. The
syslog result reports mismatches, actual private begin calls and shadow areas.
This probe is opt-in and absent from clean production packages.

## iPadOS composition and system cache

On iPadOS the render server enables triple-buffered Core Animation latency and
refresh-relative wakeups by default. `ca-triple-buffer=0` and `ca-free-wakeup=0`
restore the original scheduling. Each display holds its own monotonic timestamps.
The hook validates Objective-C return and argument types; 24A446 uses
`void beginExternalUpdate(void *, bool)`. Idle displays retain QuartzCore's answer.
macOS retains its explicit `=1` selection.

`ci-mps=1` restores MPS; iPadOS defaults to Core Image's own kernels, with an
explicit `CI_ENABLE_MPS` environment value taking precedence.

The iPadOS kernel exposes the mobile user's existing
`/private/var/mobile/Library/Caches/org.unixnu.metal` read-only at
`/System/Library/Extensions/NativeAdrenoMetal.cache`. BackBoard publishes readable
entries while retaining its worker-cache reader and live merge thread. The worker
also publishes readable entries. Applications write their private caches and
read the system layer; `gpu-prime-system=0` selects the original cache paths.
Cache keys, runtime identity, checksum, owner/mode and no-follow checks remain
active. Existing private entries become public as they are republished.

Run `bridge/frame_pacing_host.cpp` and `tools/test-system-cache-config.py` for
scheduling boundaries and combined cache writer/reader configuration. Uke source,
build and image verification are separate from on-device performance qualification.
