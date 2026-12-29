# Raspberry Pi rendering performance by commit

This catalog covers rendering changes made in `bbangert/projectm` on
`pi/render-optimizations` through `52d8cecb`. The comparison baseline is
`projectM-visualizer/projectm` master at `666e0682`. It excludes upstream
contributions, merge commits and application-only optimizations. The links
identify the fork commits containing the work. Most Pi 4 trials measured
the same changes as patches before they moved into this repository.

**Where the time went.** For equation-heavy presets like Gone Wrong, the
largest measured CPU savings came from replacing interpreter dispatch,
reusing calculations across vertices and pairing vertices with NEON.
For GPU-bound presets, avoiding full-screen copies and unnecessary tile
loads helped most. At 120 Hz the frame budget is 8.33 ms. Saving time
when a preset already meets that budget can allow more pixels or a finer
mesh without changing the displayed frame rate.

## Reading the numbers

- Each arrow compares the control and candidate in **one experiment**.
  Baselines, resolutions and caps differ between rows. Do not add the
  savings or multiply the ratios.
- FPS counts presented frames. Mesh CPU time covers one stage of rendering.
  GPU time and hardware cycle counts measure different work and can overlap
  CPU execution. A reduction in any one stage need not increase FPS.
- Unless marked otherwise, results come from a Pi 4 Model B with GLES3.
  HDMI trials used 1920×1080 at 120 Hz with live audio and shorter internal
  render sizes. The music varied between runs. Most comparisons use several
  seconds of settled playback per preset. They do not predict Pi 5 results.
- The linked measurements are archived in Universal Proxy. See the
  [trial methodology and limitations][trials] and [fork build guide](raspberry-pi.md).

## CPU work per warp mesh

| Fork commit | Work removed | Measured effect |
| --- | --- | --- |
| [`9c92f08d`](https://github.com/bbangert/projectm/commit/9c92f08da1d37a674f994580e8ba66f8a11bd602) Pi 3 warp math | Reuse row and column trigonometry and hoist shared logarithms. | The commit reports roughly **half the CPU cost of warp UV calculation** on Pi 3. No separate end-to-end FPS measurement is available. |
| [`0327f2df`](https://github.com/bbangert/projectm/commit/0327f2df523848c62747d2daffb79deea3d136d5) Retained warp geometry | Rebuild positions, radius, angle and indices only when the mesh or viewport changes. | The GLES2 smoke test checks index uploads. No isolated Pi 3 timing is available. |
| [`d8fe6ece`](https://github.com/bbangert/projectm/commit/d8fe6ece7d970cf4730605470c052a32ea4648b8) GLES2 motion vectors | Reuse horizontal positions across rows and upload indices only when the line count changes. | No isolated timing. Only affects visible motion vectors. |
| [`68b46886`](https://github.com/bbangert/projectm/commit/68b468866b383661d05c2b9f4ba113793ae6c922) Arithmetic evaluator | Compile supported equation trees into ordered operations at load time. | [Gone Wrong repeat][arithmetic_repeat], 960×540, 48×36 mesh, 60 FPS target. Mesh **5.29 → 3.09 ms**, presentation **57.16 → 60.00 FPS**, late flips **92/918 → 0/962**. |
| [`5790cf92`](https://github.com/bbangert/projectm/commit/5790cf925283f4ae907724fe63d0efb80a1abd9c) Frame invariants | Evaluate expressions shared by every vertex once per mesh. | [29-preset CPU test][invariants_cpu]. Mean of per-preset medians **0.681 → 0.616 ms** per grid. Gone Wrong **1.636 → 0.953 ms**. Squeakers took 5.9% longer. |
| [`eae96fb5`](https://github.com/bbangert/projectm/commit/eae96fb5b765c2e37ee5e9e696d634bf473cf463) Extended evaluator | Keep more math functions and conditionals without side effects on the fast path. | [29-preset CPU test][math_cpu] with invariants enabled. Mean of medians **0.605 → 0.404 ms**. Squeakers **4.876 → 1.877 ms**, Gone Wrong **1.111 → 1.101 ms**. |
| [`94f4c951`](https://github.com/bbangert/projectm/commit/94f4c9514246be00ae65c07905adb975df11239d) FP64 NEON | Evaluate two independent vertices together on AArch64 GLES3. | [Fixed mesh, 480×270, test tone][neon_fixed]. Mean mesh time **0.820 → 0.571 ms** across 12 eligible presets. Gone Wrong **1.422 → 0.870 ms**. The other 17 presets used scalar execution. |

The CPU tests for invariants and extended math use controlled inputs and
exclude GL work. Each checked 841,232 vertex results against the interpreter.
The [adaptive arithmetic trial][arithmetic_summary] illustrates why the
distinction matters. Mean FPS rose from 76.38 to 78.44, but 27 of 29
presets changed by less than one FPS. Most of the mean gain came from
Oscilloscope switching to a smaller render size at a higher cadence.

## GPU passes and memory traffic

| Fork commit | Work removed | Measured effect |
| --- | --- | --- |
| [`41aa13bf`](https://github.com/bbangert/projectm/commit/41aa13bfb7a4a0435e1858b7f1e8a03170f5e2c4) Borrowed output | Let the caller sample the preset output immediately, skipping the final copy. | [Gone Wrong][samples] at 960×540 **39.33 → 39.99 FPS**, at 640×360 **52.20 → 53.50 FPS**. At 540p more frames missed the 60 FPS deadline despite the small mean gain. |
| [`e7c99771`](https://github.com/bbangert/projectm/commit/e7c99771cbb31649efb795fb7f6d4a3713619c4b) Feedback options | Reuse the flipped image, avoid unnecessary motion-vector work and retain static geometry. | [Gone Wrong at 960×540][feedback], borrowed output baseline **39.95 FPS**. Flip reuse alone **41.40**, vector optimization alone **40.25**, static geometry alone **40.05**, all three **42.93**. Flip reuse gave the clearest individual gain. |
| [`fd12c8c0`](https://github.com/bbangert/projectm/commit/fd12c8c062df6e98fe47384c19c3ed62cf7dd416) Direct composite | Draw eligible programmable composites directly into the caller’s viewport. | [Gone Wrong at 960×540][direct], same 48×36 mesh and display scaler **49.55 → 52.85 FPS**. The subsequent 59.95 FPS result used a smaller 32×24 mesh. |
| [`25297934`](https://github.com/bbangert/projectm/commit/252979340d5b6d8ee0a4ce1bfa4e6b43a26e4b0c) Folded flips | Reflect coordinates during sampling instead of drawing orientation passes. | [Six presets][flips], 960×540, 60 FPS cap. Mean GPU time **18.32 → 16.89 ms**, mean **49.43 → 50.97 FPS**. Five eliminated all flip draws. Point sampling retained the fallback. |
| [`ee36483c`](https://github.com/bbangert/projectm/commit/ee36483cd83943ca9096538a107148b3a69c0ad1) Tile discard | Avoid loading old tile contents when a pass overwrites the entire target. | [Three presets][tiles] held 120 FPS with zero late flips at unchanged sizes. Mean GPU time **7.17 → 6.54 ms**. Partial writes still preserve prior pixels. |
| [`e03af4f7`](https://github.com/bbangert/projectm/commit/e03af4f742bc38b4f9c41583ee70ac56265b00d1) Classic direct output | Extend direct rendering to eligible classic echo, gamma and filter passes. | [29 presets][classic_direct_summary]. Direct coverage **19 → 26 presets**. Swirlie 2 held 120 FPS at unchanged size while GPU time fell **6.60 → 5.37 ms**. The [repeat][classic_direct_repeat] saved 1.30 ms. |
| [`0af9ac52`](https://github.com/bbangert/projectm/commit/0af9ac520ee019ff175aba66e31e342925446f2d) Texel offsets | Compute constant sampling offsets on the CPU for matching folded shaders. | [Offset-only V3D counters][combo_offsets]. Whole-frame active fragment cycles fell **4.89%** on Gone Wrong, **1.92%** on Altar, **1.73%** on Fractal Descent and **0.48%** on Fickle Will. Texture access counts on Gone Wrong were unchanged. |

The [offset removal trials][combo_ablation] isolated the saving from five
other experimental changes. Counter collection disturbed presentation
timing. In [separate HDMI trials][combo_hdmi] Gone Wrong held 120 FPS on
both paths and selected 832×468 feedback instead of 816×459 with offsets.
Both used an 896×504 composite.

## Changes that enable quality or reliability

These commits have no independently demonstrated steady-state FPS gain.

| Fork commit | What changed | Evidence and limits |
| --- | --- | --- |
| [`04122e53`](https://github.com/bbangert/projectm/commit/04122e5358c3426fd02661bfc7681ada0a293512) Shader cache and [`45f9e97c`](https://github.com/bbangert/projectm/commit/45f9e97c2c13265b2f20900cb0ae86a0e16884b6) offline translation | Reuse pretranslated GLSL when a cache entry matches. | Saves translation work at preset load. Cache misses still translate at runtime. |
| [`0fdb0264`](https://github.com/bbangert/projectm/commit/0fdb026434dce4d5564c2fa6dd2ebcc51cfd3d2d) Preload | Prepare and warm up a preset before switching. | Moves work away from the visible switch. No isolated frame-rate claim. |
| [`548e4246`](https://github.com/bbangert/projectm/commit/548e4246ca1eb5197fa9e9f34965786988142111) Feedback resize | Preserve the prior image while changing internal size. | Enables resolution probes without clearing trails. A resize can still cost a late flip. |
| [`b11b041e`](https://github.com/bbangert/projectm/commit/b11b041e937f0ec6ea5b6e705332388e0e0e7ec2) Split composite | Let the final direct pass use more pixels than the feedback buffer. | In the [fixed-size trial][split_composite], 23 of 26 presets using a larger composite met the target. Three others fell back to the normal path. |
| [`e7b180c6`](https://github.com/bbangert/projectm/commit/e7b180c6f36d3230ce5bb7fec8993b861d150f21) Line anti-aliasing | Compute fractional coverage for custom waveform lines. | [Gone Wrong][line_aa_hdmi] held **119.97 FPS** on both paths. Brighter feedback trails led to disabling this option in firmware. |
| [`52d8cecb`](https://github.com/bbangert/projectm/commit/52d8cecbcdeb9bcb1206ac69930c4d2c653688f1) Shape index fixes | Rebuild outline indices when counts change and split GLES2 batches before 16-bit overflow. | The stress fixture drew **818,400** expected outline indices per frame, up from **409,600**. This measures geometry correctness. It provides no evidence of a speedup. |

## Updating the catalog

Check candidate commits against an up-to-date upstream reference using
`git log --no-merges --cherry-pick --right-only upstream/master...HEAD`.
Check the actual upstream implementation too, since equivalent fixes may
have different patches. For a performance claim, record the board, preset
set, render size, mesh, cadence, control, changed option and measurement
window. Keep fixed-size comparisons separate from adaptive results.

[arithmetic_repeat]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_arithmetic_repeat.csv
[arithmetic_summary]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_arithmetic_summary.csv
[classic_direct_repeat]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_classic_direct_repeat.csv
[classic_direct_summary]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_classic_direct_summary.csv
[combo_ablation]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_combo_ablation.csv
[combo_hdmi]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_combo_hdmi.csv
[combo_offsets]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_combo_offsets.csv
[direct]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_direct.csv
[feedback]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_feedback.csv
[flips]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_flips.csv
[invariants_cpu]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_invariants_cpu.csv
[line_aa_hdmi]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_line_aa_hdmi.csv
[math_cpu]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_math_cpu.csv
[neon_fixed]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_neon_fixed.csv
[samples]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_samples.csv
[split_composite]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_split_composite.csv
[tiles]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_pi4_tiles.csv
[trials]: https://github.com/bbangert/universal_proxy/blob/2d4f5071dde22fb7f4a368652c9aeff6cc641794/docs/plans/11_milkdrop_performance.md
