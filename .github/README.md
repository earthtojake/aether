aether
======

aether is a performance fork of [Blender](https://www.blender.org) 5.2 LTS for headless rendering.
It is based on Blender's source code and is not affiliated with or endorsed by the Blender Foundation.
Blender is a trademark of the Blender Foundation.

The command line and the Python API (`bpy`) are unchanged: the executable is still called `blender`,
and scripts and `.blend` files behave as they do on Blender 5.2.4. All changes are internal, and output
is checked against stock Blender 5.2.4.

Changes from Blender 5.2.4
--------------------------

Measured on Linux with an NVIDIA RTX 4090 (OptiX), warm frames in one long-running process.

| Area | Change | Effect |
|---|---|---|
| Cycles GPU kernels | Shader sort prefix sum uses the whole thread block; sorted-index atomics are aggregated per warp | Path tracing 1.02x to 1.30x faster |
| Cycles render tiles | Temporary tile files are written uncompressed | 4K frame with default tiles: 33.8 s to 19.6 s |
| Render passes | Passes are converted in cache-sized row blocks and shared instead of copied | 4K frame with 30 passes: 12.8 s to 9.3 s |
| Subdivision | Delayed subdivision of identical meshes is computed once | 80 subdivided objects, first frame: 6.5 s to 1.9 s |
| PNG saving | libdeflate and SIMD row filtering, with the same filter choices as before | 4K 16-bit PNG at compression 90: 23.0 s to 4.9 s on one core |

How output is checked:

- **CPU renders and saved files:** bit-identical to stock. Saved PNG files decode to identical pixels;
  compressed data may differ, and files are at most 0.1% larger and usually smaller.
- **GPU renders:** not bit-reproducible even on stock Blender. GPU results are compared with stock using
  the variation between two stock runs as the limit.

Branches
--------

| Branch | What it is |
|---|---|
| `main` | Blender 5.2.4 plus the changes above |
| `blender-v5.2-release` | Unmodified upstream Blender 5.2 release branch |
| `perf/kernel`, `perf/cycles-host`, `perf/imgsave` | The individual change sets, merged into `main` |
| `perf/kernel-agg` | Experimental: per-warp shader sort counters in the OptiX kernels, a further 1.03x to 1.11x in path tracing; not merged |
| `perf/ops` | Experimental: incremental dependency graph updates for repeated add operators from Python in background mode; not merged |

Building
--------

Build as you would Blender 5.2: see the
[Blender build instructions](https://developer.blender.org/docs/handbook/building_blender/).
The precompiled libraries are those of Blender 5.2.4.

Only the asset files that a build installs are stored here with Git LFS. Test data is not mirrored:
clone with `GIT_LFS_SKIP_SMUDGE=1`, then run `git lfs pull --include="assets/**,release/**"`.
For a smaller download, clone with `--depth 1`.

License
-------

GPL-3.0-or-later, as Blender. Third-party components keep their own licenses, listed in
`release/license/license.md` (libdeflate, added in this fork, is MIT licensed).
