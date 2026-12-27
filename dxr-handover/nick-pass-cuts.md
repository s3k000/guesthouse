# Render passes cut by geometry shaders (Vulkan driver, path B): open work
State: 27 December 2026. Lines are those of Mesa `e6b84f72`, in `src/kosmickrisp/`.

**In one line:** a cure is written, but it is not fit for a game. **`KK_KOSM_PASS_PREP` has to stay 0.** That is the default since `6606ae7d`; older builds have it on.

**The problem.** Metal has no geometry shaders, so the driver runs them as compute work, which cannot stand inside a render pass. It ends the pass, computes, and begins it again: all targets are stored and loaded. In Bright Memory that happens about 220 times a frame, 96 % of it for geometry shaders.

**What it costs, measured.** The shadows of point lights, cubes of 1024 x 1024 x 6 in D16, take **20.3 of 72.2 ms**, in 189 passes a frame of about one draw each. Nearly all of these passes are pieces made by cuts. The time grows by 0.096 ms with each piece, so **the cuts cost up to about 18 ms.** How much of that is storing and loading, and how much the draw in each piece, is not separated. Before this measurement I had estimated 10 to 20 ms.

**What the branch does.** It collects this compute work and runs it before the pass, which then stays whole. A second person found the idea and the order right. It has never run on a GPU.

## What blocks it
All found by reading and by tests that give the GPU no work. The proposals are not built.

| Fault | Where | Proposal |
|---|---|---|
| **No sampler table for the work moved forward** when a command buffer begins with a render pass. A vertex, tessellation or geometry shader that samples a texture then reads address 0 | `bridge/remote/kosm_command.c:911`, `hoist_flush` | write bindings 1 and 3 of the table there, too |
| **Too much for the 64 MiB heap: several draws in one call** share it, where each had it for itself before | `vulkan/kk_cmd_draw.c:3595`, `prep_begin` | ask whether it fits also when the heap is still empty; an unknown size only with a single draw |
| **The same: line strips with adjacency** are counted with 12 bytes a vertex and take 16 | `vulkan/kk_cmd_draw.c:3556`, `heap_need` | count 16 |
| **The same: conservative rasterization with adjacency** is counted as nothing | `vulkan/kk_cmd_draw.c:3539`, `heap_need` | treat the driver's own geometry shader there as none |
| **The same: the size for tessellation can overflow** 64 bits | `vulkan/kk_cmd_draw.c:3553`, `heap_need` | take it as unknown then |
| **An indirect count is read too early:** it moves in front of an event that a fragment shader's write should come before. **Also with `=0`** | `vulkan/kk_cmd_buffer.c:1783`; `vulkan/kk_cmd_draw.c:3446` | move nothing once `prep_closed` is set |

**Why the heap matters so much:** when it is full, the kernel only returns (`src/poly/geometry.h:129`). Later kernels then write through addresses that nobody set, or the GPU hangs. One very large draw can do that with `=0`, too. So a full heap should be made harmless first: empty draws, no writes.

**Smaller:** two time stamps around such a draw in one pass can come out equal (`vulkan/kk_query_pool.c:545`).

**Before it is switched on:** the tests so far missed all of these faults. It needs pictures from a GPU for geometry shaders, layers, tessellation, indirect draws with several draws, and a command buffer that begins with a pass whose geometry shader samples a texture.

## Is it worth it?
**Yes. It is the largest single step of the frame whose cause is known** (`nick-frame-time.md`). To separate the cutting from the drawing, cure the faults above and run the game once with `KK_KOSM_PASS_PREP=4`, which changes between both ways every 4 seconds. The compute work itself, a part of 4.1 ms, stays either way.

**On path A the recommendation is another way: geometry shaders on Metal's mesh stages** (`nick-geometry-mesh.md`), with no compute pass, no cut and no heap. It is a design, not built. Compute stays for what mesh stages cannot do, such as stream output.

## Two fixes from the same branch that are approved
Both were read by a second person and are cleared for GPU tests. They do not depend on the switch.
- **Compare-exchange on textures.** Metal's may fail for no reason, so the driver tries again, at most 64 times (`src/air/nir_to_air.c:4182`). **If all 64 fail, the shader is told that the exchange took place although nothing was written.** The bound is there so that no kernel runs forever. Whether 64 is ever reached, only a GPU under heavy contention can show.
- **A missing barrier** between tessellation and a geometry shader.
