# Linux KWin Three-Driver Comparison

**Bottom line:** The KWin context loss is **not** a regression from our Mesa DXR/RT work (`d388e9df..272e475a`). All three drivers — our branch (`272e475a`), the untouched base (`d388e9df`), and the released `0.1.27` driver — lose KWin at essentially the same rate (~1 loss every 10–13 min) with the identical failure signature. Our current Mesa head `272e475a` builds cleanly on Linux Fedora for both ARM64 and x86-64, passes all Linux Vulkan raytracing and feature suites, and completes two full passes of the Bright Memory: Infinite Ray Tracing Benchmark via Steam + FEX + Proton Experimental at **14 FPS** (matching Windows Path B) on the installed host app with zero refused pipelines and zero context losses.

## Setup (Measured)
- Throwaway Fedora guest copy, KWin + Xwayland on the tested Mesa driver, desktop stress clients (`glmark2` X11, `glxgears`, `weston-simple-*` Wayland/dma-buf with window resizing) on `0.1.27`.
- Host helper: `kosm-host-watch-waits` (`e5116345`, includes PR 1's empty commit + wait/loss watcher; installed host app untouched). Every turn verified the exact `.so` SHA-256 loaded by `kwin_wayland` and `Xwayland`, with all 5 guest kernel ftrace probes (`kosm/{info,gate,fence,gatecb,opened}`) active.
- GPU `recoveryCount` remained `9 -> 9` across every run; zero GPU restarts, zero guest crashes, Fedora unchanged.

## Measured Results

### 1. Quiet Mac GPU Metal Wait Check (`quiet.sh`, no VM)
- Across all 14 combinations (7 commit shapes including shared `IOSurface` render passes, render->compute barriers, and `MTL4TimestampGranularityPrecise`, with/without preceding wait), completion reports were held back **140/140** without the empty commit and **0/140** (0.0 ms delay) with it; `scene` model went **5/6 -> 0/6** stalls. After a 4.00 s unanswered wait timeout, subsequent commits reported **no error**.

### 2. Balanced 3-Driver KWin Soak (3 x 15-min alternating turns; plus earlier 10-min pre-run)
| Driver (Mesa commit) | Main run: time / runs / losses | Combined (+ pre-run): time / runs / losses | Observed rate | 95 % upper bound (main) |
|---|---:|---:|---|---|
| `ours` (`272e475a`, `win-dxr-rt-next`) | **38.9 min** / 92 / **3** | 46.8 min / 110 / **4** | ~1 per 11.7–13.0 min | <= 1 per 5 min |
| `base` (`d388e9df`, `pvg-air`) | **38.6 min** / 90 / **3** | 48.4 min / 114 / **3** | ~1 per 12.9–16.1 min | <= 1 per 5 min |
| `old` (`0.1.27`, released) | **37.8 min** / 88 / **4** | 37.8 min / 88 / **4** | ~1 per 9.5 min | <= 1 per 4 min |

*(Pre-run had `ours` 7.9 min / 18 runs / 1 loss; `base` 9.8 min / 24 runs / 0 losses. Two harness bugs were fixed before running: clearing the Mesa/CLC build directories between `base` and `ours` builds, and clearing stale `/root/soak/lost` + `who` files on recorder start.)*

### 3. What the Recordings Say for All 11 Losses (Who Waited on Whom)
| Loss | Driver | KWin lost commit | Open gates | KWin missing-signal waits | Host AGX log |
|---|---|---:|---:|---:|---|
| `ours-180445` (pre) | `272e475a` | `167578` (`N+2`) | 0 | 0 | 7x `AGX: Channel error 2` |
| `ours-184340` | `272e475a` | `49504` (`N+2`) | 0 | 0 | 5x `AGX: Channel error 2` |
| `ours-201625` | `272e475a` | `98091` | 0 | 0 | 5x `AGX: Channel error 2` |
| `ours-202334` | `272e475a` | `174910` | 0 | 0 | 5x `AGX: Channel error 2` |
| `base-190028` | `d388e9df` | `104896` (`N+2`) | 0 | 0 | 5x `AGX: Channel error 2` |
| `base-194429` | `d388e9df` | `46549` | 0 | 0 | 5x `AGX: Channel error 2` |
| `base-195022` | `d388e9df` | `97829` | 0 | 0 | 5x `AGX: Channel error 2` |
| `old-191203` | `0.1.27` | `9286` (`N+2`) | 0 | 0 | 4x `AGX: Channel error 2` |
| `old-191455` | `0.1.27` | `18813` | 0 | 0 | 4x `AGX: Channel error 2` |
| `old-192514` | `0.1.27` | `266834` | 0 | 0 | 4x `AGX: Channel error 2` |
| `old-204526` | `0.1.27` | `63304` | 0 | 0 | 5x `AGX: Channel error 2` |

- **Nobody owed KWin a signal or held a gate:** Across all 11 losses, `gates not opened` was `none`, KWin had **zero** `"has a wait in Metal and no signal there"` lines, and every queue in `WATCH.txt` had `handed == encoded == signalled` with its encode thread idle (`at op 0x00`). Every loss reported `kosm: the context is lost: state 2, error 8 (detail 1)` (Metal error 1, timeout).
- **Trace proof (verified in full on `ours-180445`, `ours-184340`, `base-190028`, `old-191203`):**
  - On the failing frame, KWin emitted **0 cross-context GPU waits** and **0 gates**. Its lost commit was always KWin's unexported 3rd-of-4 frame commit (`N+2`, no `dma_fence`).
  - **All 6–7 active Metal queues — including independent wait-free `0.1.27` client queues (`weston-simple-*`, `Xwayland`) — froze simultaneously for `4.002–4.004 s`** (zero `dma_fence_signaled` on those queues), then thawed together within ~1 ms alongside `4–7x AGX: Channel error 2` when KWin's `N+2` commit timed out.
- **Watcher false positive noted (`event 262150..262155` on `weston-simple-vulkan`):** `WATCH.txt` and clean-turn logs printed `"no signal there"` on `weston-simple-vulkan` swapchain semaphore IDs (`signalled 2`, target `3..34`). Trace timestamps confirm those commits finished in `0.25–0.68 ms`; `kosm_host_watch.h` stores only the 32-bit object ID without a generation check, so LIFO ID reuse during window resize compares an old semaphore's `next_point` against a freshly created semaphore at the same ID.

### 4. Linux Vulkan Raytracing & Feature Suites on `272e475a` (Installed Host App)
Verified in a fresh throwaway Fedora copy (`host.out`: **0 refused pipelines, 0 context losses**, `recoveryCount` `9 -> 9`):
- **Advertised RT/feature extensions:** `VK_KHR_acceleration_structure` (rev 13), `VK_KHR_ray_tracing_pipeline`, `VK_KHR_ray_query`, `VK_KHR_ray_tracing_maintenance1`, `VK_KHR_ray_tracing_position_fetch`, `VK_EXT_mesh_shader`, `VK_EXT_device_generated_commands`, `VK_EXT_fragment_shader_interlock`, `VK_EXT_conservative_rasterization`.
- **All suites passed:** `rt_pipeline` **14/14** (inlined), **14/14** (`KK_KOSM_RT_INLINE=0` stack), **14/14** (`KK_KOSM_RT_SPLIT=3` split); `ray_query` **10/10**; `mesh` **23/23**; `as_order` **12/12**; `update-merge` (`KK_KOSM_MERGE_PASSES=1`) **1/1**; `texel_buffer`, `denorm`, `timestamps`, `image_copy` **4/4**; `fragment`, `unused_targets`, `dgc` **3/3**; `vkcube --c 120` (Wayland) **PASS**. (`sparse` skipped as expected on the installed host; `atomic64`/`guest_heap` do not build standalone in this harness.)

### 5. Linux Steam + FEX Raytracing Benchmark on `272e475a` (Installed Host App)
Verified in a fresh throwaway Fedora copy, building both ARM64 (`366535dcfe456f74`) and x86-64 (`da215bd16c150a29`) Mesa `272e475a` drivers:
- **Stack & settings:** Steam (App 1409670, Bright Memory: Infinite Ray Tracing Benchmark) -> FEX (`2612.1`, x86-64) -> Proton Experimental (`11.0-20261221`) -> `vkd3d-proton 3.2.0` (`VKD3D_FEATURE_LEVEL=12_1`, `VKD3D_CONFIG=dxr,dxr11`, `EXT_dgc` active) -> `KK_KOSM_RT_SPLIT=3 KK_KOSM_PASS_PREP=0`, `1280x720` windowed swapchain (`BufferCount=3`), RTX Low, `-nothreadtimeout` (UE4's summary banner kept a stale `2560X1080` label after `Alt+Enter` out of fullscreen, while `vkd3d-proton` confirmed the `1280x720` swapchain).
- **Results:** **Pass 1 (cold):** **14 FPS** displayed (`937` frames, CSV harmonic mean `14.32 FPS`, median `14.75 FPS`, `43` rows at `8.0 FPS` floor). **Pass 2 (warm, ~75 s wall):** **14 FPS** displayed (`975` frames, CSV harmonic mean `14.42 FPS`, median `14.90 FPS`, `39` rows at `8.0 FPS` floor) — on par with Windows Path B (`916`/`941` frames, `14.00`/`13.94` CSV harmonic mean).
- **Stability & rendering:** **61,440+** RT launches across 8 raygen shaders (`61,440/61,440` shader records resolved in copy source, `0` missed); **0** refused pipelines in `host.out`, **0** context losses or guest errors, `recoveryCount` `9 -> 9`; clean raytraced puddle/car/armor reflections observed in mid-run captures.

## What a Loss-Free Run Proves and Does Not Prove
- A loss-free run **never proves zero defects** — it only sets a statistical upper bound on the failure rate (e.g., 0 losses in 10 min only rules out rates worse than ~1 per 3.3 min at 95 % confidence; 0 in 45 min only rules out ~1 per 15 min). That is why the earlier 11-min `0.1.27` run and 9.8-min `d388e9df` pre-run saw 0 losses even though both actually lose roughly every 10–13 min.
- Conversely, reproducing 3–4 identical losses on **every** driver (`ours`, `base`, `0.1.27`) proves this failure is pre-existing and **not** introduced by `d388e9df..272e475a`.

## Hypothesized / Open for Next Investigation (Not Proven)
- **Ruled out for this loss:** PR 1's empty commit failing on KWin's commit shapes (`quiet.sh` 140/140), cross-context wait/gate deadlocks (`kosm-host-hold-waits-2` would not prevent wait-free commits from stalling), and our Mesa timestamp changes (`59aee918`/`e7ad17e3`, absent from `d388e9df` and `0.1.27`).
- **Open cause (hypothesis):** Because all three guest drivers hit the exact same 4.00 s multi-queue freeze on KWin's unexported `N+2` commit (consistent with Zink's per-frame `GL_TIMESTAMP`/`GL_TIME_ELAPSED` flush) under 7-queue contention with `4–7x AGX: Channel error 2`, the trigger appears to be in the shared Metal 4 host encoding / AGX firmware interaction (possibly counter heap / timestamp / barrier / multi-queue scheduling on Apple M6) rather than our DXR Mesa changes.
- **Next steps for follow-up:** (1) Capture the exact wire records inside KWin's `N+2` commit to see what Metal 4 ops `0.1.27`/`d388e9df` emit there; (2) add a generation/serial check to `KH_WAITS_EVENT` in `kosm_host_watch.h` if keeping the watcher.
