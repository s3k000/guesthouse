# The Mac helper: Mesa branch `kosm-host-next`

27 December 2026. Tip `aaa60e41`, 30 commits and a merge on `d388e9df`, the commit Guesthouse pins today. On the fork github.com/s3k000/mesa, no pull request yet. Everything was measured on one M6 with macOS 27.3.1.

**State:** read a second time on our side, no open finding. The game Bright Memory: Infinite ran with it in the Windows guest, two passes without a fault, and before that with two earlier states (`65172ddf` and `69cc925c`). It was one machine, an M6, and one game.

## What it brings

| Part | Before | Now | How it was shown |
|---|---|---|---|
| **Shader store** | 128 files, 512 MB. A game with ray tracing filled it in a day, and kernels that take a minute to build were thrown out | 1,024 files, 2 GB. Large kernels stay longest. Saved at the latest 30 s after a build, and at once when the helper is to end | Tests on the Mac. In the game the menu came after 25 s with stored shaders |
| **Priority** | A large kernel the game waits for was built slowly to the end | It is raised as soon as somebody waits. At most 16 large builds hold a thread | A quarter of a game's kernel: 14 to 23 s before, 9.5 to 10.5 s now, three runs each |
| **"It is built"** | The driver could not know | The driver can ask to be told, and can say which kernel is not urgent. Bits 3 and 4 of `features2` | Tests, and the game with small kernels, which needs this |
| **Progress** | A long build looked to the guest like a helper that hangs | Two numbers tell it how far its work is. Bit 5 | Tests only |
| **Compiler crash** | One bad shader took the good ones beside it along | They are built again, alone | 46 good shaders beside a bad one: 42 or 43 were there before, all 46 now |
| **Small faults** | A buffer in a heap could end the helper, a wait could stand still, and three more | Corrected | A test each for the first two. One of the others is from reading only |

The game's large step, from 5 or 6 to 13 or 14 frames, comes from the driver's small kernels. The helper makes them possible, it is not the cause.

**Old and new go together:** an old driver works with this helper, and a new driver with the old helper, without the new things. This was tested on the Mac, with records and drivers, not in every combination in Windows.

## How to start a VM from such a build

**The whole app:** set `MESA_COMMIT` and `MESA_TREE` in `mac/build-kosm-host.sh`, run it, then `mac/nightly.sh --helpers`. This is the usual way. We did not use it for this branch.

**A copy of the installed app**, as we did:
1. Build the library with `mac/build-kosm-host.sh`, with `MESA_URL`, `MESA_COMMIT` and `MESA_TREE` set to your checkout.
2. Copy `Contents/Helpers`, `Frameworks` and `Resources` of the app into a new folder with the same layout. Put the new `libkosm_host.dylib` into its `Helpers`.
3. Sign three files ad hoc (`codesign --force --options runtime -s -`): the library, `guesthouse-vm`, and `guesthouse-pvg-host`. The last one needs `--entitlements mac/Nightly/entitlements/guesthouse-pvg-host.adhoc.entitlements`.
4. **Save the shader store:** copy `~/Library/Application Support/Guesthouse/kosm/machines/<machine>`. Both apps use it, and the released one cuts it back to 128 files and 512 MB at each start.
5. Shut Windows down, then run `Helpers/guesthouse-vm start <machine>` from the copy. To go back, shut down and start it from the installed app.

In `Run/<machine>/host.out` look for `pipeline store ... archives` (how many it opened), `leaves the store` (should be rare) and `compiled a second time` (Metal's own cache is missing).

## Proposal: six small pull requests

In this order. Fold the corrections into the change they belong to, so that no merge is left.

| | Topic | Commits | Lines |
|---|---|---|---|
| 1 | Split two wire headers below 1,000 lines. The compiler sees the same text | `f277b6ce` | +463 −425 |
| 2 | Small faults | `808a1198` `799e14de` `f32d6260` `8978613c` `c9eddb05` | about +430 −20 |
| 3 | Compiler crash | `572f7690` | +361 −69 |
| 4 | Shader store and priority | `4dcbc522` `183a05ef` `3cfb204e` `3b3fdf58` `c49562ae` `cc9c3d74` `c6d81cfe` `712b7993` `412a1215` `e790679b` `69cc925c` `59090f5e` `e3fa6992` | +1,388 −386 |
| 5 | "It is built" | `af0f3038` `a3922564` `79f9a52c` `ae4b5d98` `6fa9cb51` `65172ddf` `b4380bc1` | about +670 −65 |
| 6 | Progress | `f13e0266` `cc3b3ad1` `56d6cb1a` | +302 −28 |

- **2 and 3 are there already** as branch `kosm-host-small-fixes`, with a text. If they go first, 1 follows.
- 4 needs 3, and 5 needs 4. If 4 is too large: first the store, then the priority.
- I tried the order commit by commit. Parts 4, 5 and 6 conflict in places, mostly in the tests. For each, compare with the tip: that is the state that was tested.

**Then Guesthouse, in one pull request:**
1. The new commit in `mac/build-kosm-host.sh` (with its tree) and in `.github/workflows/windows-pvg.yml`.
2. The header copies of both guest drivers, with two new files, and the checks for them: `b25ba1bef` on `win-dxmt-progress`. `THIRD-PARTY.md` line 35 still needs `driver/kosm_kernel_records.h`.

Without both together `tests/kosm/check-protocol.sh` fails. If you move the pin after each part, the copies have to go along with 1, 5 and 6. The driver's use of the progress numbers is a change of its own, after that.

## Not tested

- **The Linux module.** `pvg.ko` was not built with the split headers, only the headers' syntax was checked. Nor were the Windows drivers built with them. Linux as a guest did not run with this helper.
- **Each pull request by itself.** The helper's tests ran on the whole branch. Run `tests/archive.py`, `tests/waits.m` and `fuzz/regress.sh` on every part.
- **`regress.sh` in the second reading.** It passed once on the tip, 40 of 40, and nobody repeated it.
- The harness commands that give the GPU work, among them the ray tracing ones.
- A full disk, a store near 2 GB, other games, a Mac other than the M6.

## Good to know

- Metal leaves a folder `gpuarchiver-...` behind at each save of the store, 382 of them with about a gigabyte in five days. The cure is in Guesthouse, branch `mac-gpuarchiver-cleanup`, with a text, and has not run with a machine.
- If Metal's cache is missing, the store builds a pipeline a second time. A helper that is stopped in that moment can lose what was not saved.
- `win-dxr-rt-first`, the faster Vulkan driver, conflicts with this branch in eight files. Not resolved.
