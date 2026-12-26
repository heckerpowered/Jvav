# ASCII software rasterizer

Render a rotating torus directly into a grid of ASCII characters. Jvav rasterizes
the triangles on the CPU. At startup, Cairo measures a font to build the shading table.

## Run

From the repository root, use a local build that includes `std.io.terminal`.

```sh
build/lakers --project examples/ascii-rasterizer run --release
```

On an ANSI terminal the animation redraws in place without a frame cap. Press Ctrl+C to stop it.
The canvas follows the terminal size up to 160 columns by 48 rows. The projection
assumes each character is twice as tall as it is wide.

Add `--fps` to show the number of frames successfully flushed per second in
the upper left. The first estimate appears after one second. Terminal buffering
and display refresh can cause the visible frame rate to differ. An uncapped loop
can use a full CPU core and generate substantial output, especially over SSH.

## Match the font

Pass your terminal's font family with `--font`. The program cannot read the
terminal's profile. Defaults are Menlo on macOS, Consolas on Windows and
monospace on Linux. Cairo can substitute another font if a family is unavailable.

On Apple Silicon with Homebrew Cairo, include the library directory when launching
from the repository root. For Intel Homebrew, use `/usr/local/lib`.

```sh
DYLD_FALLBACK_LIBRARY_PATH=/opt/homebrew/lib build/lakers --project examples/ascii-rasterizer run --release -- --font Menlo --fps
```

The dynamic loader looks for `libcairo.2.dylib` on macOS, `libcairo.so.2` on
Linux and `libcairo-2.dll` on Windows. If calibration fails, the program warns on
standard error and uses the built-in ramp. An explicit `--font` makes that failure
an error so it is easy to tell when calibration was skipped.

[font.jvav](src/font.jvav) renders all 95 printable ASCII characters at 24 pixels
into equal-sized tiles. Summing alpha includes partially covered pixels.
For each of 256 brightness levels, the table stores the character with the
nearest coverage relative to the densest glyph. Terminal hinting, font size
and antialiasing can change the apparent brightness.

## Save a frame

Use `--still` for one frame. Redirecting standard output also selects a single
frame, with 96 columns, 32 rows, no FPS label and no escape sequences.

```sh
build/lakers --project examples/ascii-rasterizer run --release -- --still
build/lakers --project examples/ascii-rasterizer run --release > torus.txt
```

## How a frame is drawn

1. [torus.jvav](src/torus.jvav) rotates the surface and its normals, computes
   diffuse lighting at each vertex and projects the mesh into 2,304 triangles.
2. [rasterizer.jvav](src/rasterizer.jvav) samples each character cell at its
   center. Three signed edge functions give the barycentric weights. The nearest
   triangle wins by having the largest interpolated `1/z`.
3. Dividing interpolated `light/z` by `1/z` recovers the perspective-correct
   brightness. It selects a character from `ramp`. Spaces mark uncovered cells.
4. A Sobel filter measures the gradient of the final coverage mask. The tangent
   selects `-`, `_`, `|`, `/` or `\` along the outer silhouette and the hole.
   Interior triangle seams do not contribute.
5. [main.jvav](src/main.jvav) flushes the completed text frame to standard output.

To draw another mesh, submit projected vertices to `ascii_frame.triangle`.
The rasterizer bounds each triangle to the canvas. Keep geometry in front of
the camera or clip it against a near plane before projection.

## Compare Jvav and C++ at 160 × 48

The separate [benchmark](bench/run.py) fixes the canvas size. The interactive
example still follows the terminal. Use a terminal at least 161 columns wide
and 49 rows high and leave it at the same size throughout the run.

From the repository root on Apple Silicon with Homebrew Cairo and Clang, run

```sh
cd examples/ascii-rasterizer
mkdir -p .lakers/bench
../../build/project -O3 src/font.jvav src/rasterizer.jvav src/torus.jvav src/output.jvav bench/main.jvav -o .lakers/bench/jvav
clang++ -isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk -std=c++20 -O3 bench/reference.cpp -o .lakers/bench/cpp
DYLD_FALLBACK_LIBRARY_PATH=/opt/homebrew/lib python3 bench/run.py
```

The driver shares the Jvav font table with [C++](bench/reference.cpp) and
compares all 600 poses byte for byte before timing. Each single-threaded
run warms up for 600 frames, then times 6,000 frames using a monotonic clock.
Both programs advance the scene by 1/60 second per frame without sleeping.
Startup, font measurement, mesh creation and the FPS overlay are excluded.

- `pure` clears the buffers, transforms the mesh, shades and depth-tests
  triangles, draws silhouettes and samples one output byte per frame.
- `terminal` adds a cursor movement and a full frame write to the terminal
  on every iteration. The rate measures submission through the terminal
  device. It does not measure how many updates the display presents.

The driver alternates the run order and prints the median of five trials
per implementation and mode. Raw samples are in `.lakers/bench/results.jsonl`.
