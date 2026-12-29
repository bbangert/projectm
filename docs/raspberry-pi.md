# Raspberry Pi rendering branch

The `pi/render-optimizations` branch combines upstream projectM with the
GLES2 backend, shared offline/runtime shader translator and rendering
extensions used by Universal Proxy. Keep `master` tracking upstream and
merge upstream changes into this branch before updating the consumer SHA.

See [Raspberry Pi rendering performance by commit](raspberry-pi-performance.md)
for fork-specific speedups, coverage and measurement limits.

Initialize the pinned evaluator with
`git submodule update --init vendor/projectm-eval`. The mesh evaluator
reads its internal expression trees, so this branch builds the bundled
sources including their checked-in scanner and parser.

Use `ENABLE_GLES=ON` and select `ENABLE_GLES2=ON` for Pi 3 or
`ENABLE_GLES2=OFF` for Pi 4 and 5. Two GLES3 build options default to off.

* `PROJECTM_TEXEL_OFFSETS` precomputes constant feedback sampling offsets.
* `PROJECTM_LINE_AA` uses analytic coverage for custom waveform lines.

The application controls feedback features, output paths, mesh size,
resolution and frame pacing. Build the preset pack translator from the same
commit as the player. Version 2 shader keys account for the updated HLSL
translator. Old cache entries miss and the player translates on demand.

For host tests configure with `BUILD_TESTING=ON`, `BUILD_TRANSLATOR_HARNESS=ON`,
`ENABLE_PLAYLIST=OFF`, `BUILD_SHARED_LIBS=OFF` and, for GLES,
`ENABLE_GLES_SMOKE_TEST=ON`. Build and run
`EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1 ctest --output-on-failure`
from the build directory.
