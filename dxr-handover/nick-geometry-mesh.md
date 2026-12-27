# Geometry shaders on mesh stages (Windows guest, our D3D12 driver)

State of 27 December 2026. This is a design. Nothing of it is built, except where it says so. "Read" means read in the code or in Apple's and Microsoft's documents, not tried.

## The problem

Metal has no geometry shaders. Our D3D12 driver (path A) has three ways today:

| Pipeline | Today |
|---|---|
| Geometry shader that only copies triangles | folded into the vertex shader, no extra cost |
| Any other geometry shader | in compute |
| Tessellation and a geometry shader together | **refused** (`E_NOTIMPL`) |

**The compute way is expensive.** Each draw ends the render pass, runs two kernels into scratch memory and starts the pass again with its contents loaded. A draw that needs more than 16 MiB in one scratch buffer is left out. Bright Memory: Infinite draws its point light shadows this way: one triangle to up to six cube faces, at most 18 vertices. Path B, KosmicKrisp under Vulkan, does it in compute too.

**The refused case ends the game.** It has one such pair of shaders, the point light shadow of tessellated surfaces. `RUXN_LEAVE_OUT_GEO_TESS=1` makes the pipeline and leaves its draws out, so the rest can be tested. It is off by default. The game ran through with it on path A.

## Recommendation

**Run geometry shaders on Metal's mesh stages.** No compute pass, no cut, no scratch memory. Do it in two steps, and keep compute for what mesh stages can't do.

### Step 1: geometry shaders without tessellation

**Most of it is there.** DXMT has the pipeline (`MTLD3D12GeometryGraphicsPipelineStateImpl`), the converter code and the direct draws. Our driver goes around them, because the device had no mesh stages before Kosmodrom 1.10. Conservative rasterization already runs this way here, also with a geometry shader.

In `CreateGraphicsPipelineState`: first the fold, as now. Then the mesh way if `RuxnKosmHasMesh()` and the pipeline is within the limits below. Else compute. Add a switch to compare the two.

Start with lists and direct draws. These gaps need work before the rest can follow (all read):

| Gap | What happens |
|---|---|
| Indexed strips with a cut | triangles after a cut can be the wrong way round, and `SV_PrimitiveID` is wrong. `airconv`'s conservative rasterization has a cure for the first |
| ExecuteIndirect | most such draws are skipped with a warning |
| Instanced geometry shaders | all primitives of instance 0 come first, then instance 1. Direct3D wants all instances of one primitive first |
| Cost | one mesh group for each primitive, about 60 ns each on an M5 (measured with conservative rasterization). Put several primitives into a group |

### Step 2: with tessellation

Tessellation already runs on mesh stages. The object stage runs the vertex and hull shader and cuts each patch into strips of up to 128 triangles. The mesh stage runs the domain shader. New is a mesh function that finds the three corners of a triangle, runs the domain shader for each, and then the geometry shader.

- For 18 vertices, 14 triangles fit into a mesh group, so each strip is drawn in several parts.
- The surface and its shadow get the same shape, as both use the same tessellator.
- The domain shader runs three times for each triangle.

## Limits

| | |
|---|---|
| Vertices from one geometry shader call | 256. Direct3D allows up to 1,024: compute |
| Output of one mesh group | 32 KiB |
| Outputs of the vertex shader | 32 with triangle lists, 31 with every other topology (payload size) |
| Stream output | not possible on mesh stages: compute |
| Ray queries in the pixel shader | Apple says ray tracing in render pipelines doesn't go with mesh stages: compute |

### Older Macs

Every Mac the app supports (Apple silicon, macOS 26) has mesh stages. From Apple's Metal Feature Set Tables of 23 October 2026:

| | M1, M2 | M3 and later |
|---|---|---|
| Object groups in a draw | no limit | no limit |
| Mesh groups from one object group | **1,024** | 1,048,575 or more |
| Indirect mesh draws | **no** | yes |

- **Step 1 fits everywhere:** at most 32 primitives times 32 instances, 1,024 groups.
- **Step 2 on M1 and M2:** a patch at factor 64 needs up to 650 groups with 18 vertices, but a geometry shader with many vertices passes 1,024. Then several object groups have to share one patch.
- **Check this now:** our driver tells DXMT that every Mac is an M4 (`MTLDevice_supportsFamily` in `winemetal_pvg.c`). So DXMT's own caution for older chips never works, and indirect mesh draws are used on every chip. The real family is in the device page (`caps.apple_family`). Nobody has tried an M1 or M2.
- **Without mesh stages** (an old Mac app, or `KK_KOSM_MESH=0`): fold or compute, as now. Tessellation with a geometry shader stays an error.

## Order and winding

- **`SV_PrimitiveID` with tessellation is the number of the patch.** All its triangles have the same one. It starts again with each instance.
- **Inside a patch the order is free** in Direct3D, but it has to be the same each time. The first vertex of a triangle is free too.
- **Between patches it is strict:** all of one patch before the next. Today's tessellation doesn't promise that. Several patches share an object group and take places for their strips with an atomic counter, so the strips of different patches can mix. It can show with blending. Count first and then give out places, or take one patch for each group.
- **The way round** comes from the hull shader's `outputtopology`. The existing code handles both ways.
- **Metal's documents name no order between mesh groups.** Test it with blending before relying on it.

## Size

Guesses: step 1 for lists and direct draws is a small change in one file, plus tests. Its gaps are perhaps 300 lines. Step 2 is about 400 lines in the converter, 150 in DXMT and 600 of tests.

## How to test it

1. **On the CPU, at every change.** `tests/check-pipelines.py` sends shaders through the converter in the forms their pipelines ask for, with LLVM's verifier. All 427 shaders captured from the game pass, also as the DXIL that Windows makes of them. Metal's compiler hasn't seen them.
2. **Against Microsoft's software renderer (WARP), without a GPU.** A small Windows program draws patches with stream output and writes down every triangle the geometry shader gives. The converted functions then run on the Mac as ordinary code and are compared with that file. This program isn't written.
3. **The tessellator alone.** `tests/check-tessellator.py` compares ours with the one Microsoft published (branch `win-dxr-geo-tess`, 15 s). **It fails today:**
   - With fractional factors the points lie elsewhere, by about a tenth of an edge at worst. The factors of this game's pair are fractional.
   - In quad patches some neighbouring triangles miss each other by up to 6/32768 of the patch. Triangle patches meet exactly.
   - The covered area is right. Whether any of it can be seen isn't known.
4. **Then on a GPU:** small draws first, under a watchdog. An endless shader can take the whole Mac down, so every loop needs a bound. Compare with compute through the switch: `d3d12more`'s geometry cases, blending, strips with cuts, then the game's shadows and the frame time.

**The gain isn't measured.** On path B about 230 such cuts a frame were counted in this game.

## Path B

The same idea would fit KosmicKrisp: the geometry shader as a mesh stage, compute only for transform feedback. That is new work in Mesa's shader lowering and hasn't been looked at closely.
