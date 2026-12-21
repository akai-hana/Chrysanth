<div align="center">

# Chrysanth【菊】

###### The fastest X11 wallpaper shader renderer.

![](https://github.com/akai-hana/assets/blob/d1593f11eafa6a76944396aae454130d3071923b/demos/chrysanth.gif)
</div>

### Quick anchors

- [About 菊](#about-菊)
- [Build](#build)
- [Usage](#usage)
- [Config](#config)
- [Benchmarks](#benchmarks)
- [License](#license)

## About 菊

Chrysanth is a shader renderer for X11 desktop wallpapers.

It renders GLSL fragment shaders to your background wallpaper (X11's root window pixmap), allowing to have a live shader render as your desktop's wallpaper.

It offers several QoL features, such as fullscreen and maximized window detection to smartly pause/resume the shader, as well as a config file to manage exceptions, rendering settings, shader-picking randomization on launch, and command wrapping/appending to tie a compositor to Chrysanth's lifecycle.

Shaders that never change (no `iTime`/`iFrame`) are drawn once and then idle; shaders that only use `iDate` refresh once per second. Optional automatic resolution scaling (`dynamic_scale` / `-D`) lowers the render scale when an animated shader cannot keep up and raises it again when there is headroom.

Chrysanth is compatible with regular .frag files, or Shadertoy-downloaded shaders.

---

This shader renderer is extremely fast because it works entirely on the GPU.

Some alternative X11-root shader renderers draw to an offscreen buffer, and do a GPU -> CPU readback, plus an upload over the X socket.

Chrysanth optimizes the rendering pipeline by completely skipping any sort of buffering, and rendering straight to the X root background itself (binding to the pixmap as a GLX drawable). This way, the shader is rendered entirely by the GPU, without any kind of copy, CPU readback processing, shared memory upload or X socket handling.

Also thanks to this, Chrysanth is compatible with any compositing done, since picom already composites windows against the same pixmap Chrysanth renders into, so it'll composite like it would with any regular wallpaper.

## Build

```
# Download
git clone https://github.com/akai-hana/Chrysanth
cd Chrysanth

# Install (optional)
make                          # builds ./chrysanth
make install                  # binary to /usr/local/bin, example config and shaders to /usr/local/share/chrysanth
make install PREFIX=~/.local  # the same without root
make install-config           # config and shaders to ~/.config/chrysanth/ (set `shader` there)
make test                     # smoke tests (renders too when DISPLAY is set)
```

`make install-config` keeps an existing config and `shaders/` directory; pass `FORCE=1` to replace them.

On Debian/Ubuntu, the build dependencies are `build-essential libx11-dev libxrandr-dev libxext-dev libxfixes-dev libxss-dev libgl1-mesa-dev`.

## Usage

```
chrysanth -f shader.frag [options]
```

.frag file and additional options can be configured on Chrysanth's config (`~/.config/chrysanth/chrysanth.conf`), or passed directly on the CLI.

See `chrysanth --help` (or `-h`) for more info.

---

Re-running Chrysanth replaces the launched instance. If any compositor is running, it keeps it alive too.

This makes re-exec-ing a safe way to switch shaders.

## Config

An example config file is provided; it is a working setup you can copy and edit.

Chrysanth looks for `chrysanth.conf` in `~/.config/chrysanth/`, or next to the binary, so a cloned repo can be self-contained. Relative shader paths in the config are resolved against the config file's directory; paths given on the command line are relative to the current directory.

You can also specify one through CLI (`chrysanth -c file.conf`).

---

Tip: to get the `WM_CLASS`/`WM_NAME` of a window (to configure exceptions), run the following command and left-click the window:

```
xprop | grep -E "WM_CLASS|WM_NAME"
```

`fullscreen_pause_exceptions` (`-k`) matches a window's `WM_CLASS` (either of its two strings), while `fullscreen_kill_compositor` (`-K`) matches either its `WM_CLASS` or its title (`WM_NAME`).

`fullscreen_kill_compositor_borderless` (`-B`) is for games that run in borderless mode: a plain window sized to the screen, without `_NET_WM_STATE_FULLSCREEN` (osu!lazer's default). Such a window is treated as fullscreen when it fills at least 95% of the root, and the compositor is stopped exactly as with `-K`. This keeps maximized/tiled windows of other applications from triggering it.
TODO: make it so that both accept wm_class and wm_name, no need for behavior distinction

Opaque fullscreen windows covering the whole root pause rendering. Opaque maximized windows covering the whole root pause it too, but never stop the compositor: `-K` applies to fullscreen windows only. `fullscreen_pause_exceptions` (`-k`) excludes both fullscreen and maximized windows from pausing (unless a `-K` window is actually fullscreen).

`dynamic_scale` (or `-D on`) lets Chrysanth lower the render scale automatically when an animated shader cannot keep up with the target FPS, and raise it back toward `scale` when there is headroom. It is off by default, never drops below 10% of the root and is only applied to shaders that animate over time.

## Benchmarks

All renderers were measured headless on a dedicated Xwayland display (`:1`), backed by a 1920×1080 sway output, running the same shader. The shader is deliberately cheap (an animated cosine palette), so the result is dominated by each renderer's presentation pipeline rather than by GPU shading. The machine is an AMD Ryzen 9 6900HX with a Radeon 680M iGPU, Mesa 26.3.1, Xwayland 24.1.15, sway 1.12, and Linux 7.2.15.

Each value is the median of 3 runs (5 s warmup, 10 s measurement). CPU is the percentage of one core; RSS is the peak of the renderer's process tree. Frames were counted at the X server — one `_XROOTPMAP_ID` PropertyNotify per frame for root renderers, one XDamage notification per frame for window renderers — not taken from each application's own counter. The X-level counts agreed with the applications' own frame counters (shadow: 60.0 FPS, neowall: 62.3 FPS) within 2%.

| Renderer | Presentation | FPS | Client CPU | Xwayland CPU | sway CPU | Total CPU | RSS | Startup |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| **Chrysanth** | direct GLX into the root pixmap | 60.1 | 0.3% | 0.3% | 0.1% | **0.8%** | 55 MB | 0.06 s |
| shadow `-m root` | GPU→CPU readback + `XPutImage` every frame | 59.9 | 39.1% | 18.9% | 0.3% | **58.3%** | 130 MB | 0.7 s |
| shadow `-m background` | GLFW window | 59.9 | 4.4% | 0.9% | 1.0% | **6.2%** | 112 MB | 0.8 s |
| neowall (X11) | EGL window | 63.4 | 2.2% | 1.1% | 0.8% | **4.1%** | 67 MB | 0.14 s |

On this machine Chrysanth's renderer + X server cost is well under 1% of a core: about 5× lower than neowall, 8× lower than shadow's window mode, and roughly 70× lower than shadow's root mode. The gap is the readback and upload. shadow's root mode moves a 1920×1080×4 B frame from the GPU to the CPU and then over the X socket 60 times a second (~500 MB/s), while Chrysanth renders into the pixmap the compositor already uses.

<details>
<summary>Benchmark shader</summary>

```glsl
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
    vec2 uv = fragCoord / iResolution.xy;
    vec3 c = 0.5 + 0.5 * cos(iTime + uv.xyx * vec3(2.0, 3.0, 4.0));
    fragColor = vec4(c, 1.0);
}
```

shadow used the equivalent plain GLSL form, with `uniform vec2 resolution`, `uniform float time` and `out vec4 diffuseColor`.
</details>

A few caveats:

- **Xwayland does not composite the X root** in rootless mode: the root renderers produced their pixmaps but they were not scanned out, so sway's CPU is near zero for them. On a real composited desktop the compositor would add a full-screen pass for both; the client and X server columns are the directly comparable part.
- **neowall was not capped** at 60 FPS: its explicit frame limiter misbehaved on this headless output, so it free-ran at ~63 FPS (its own counter said 62.3). It is also a window-mode renderer; its root-pixmap update is throttled to 1 Hz for Conky-style tools.
- **RSS includes language runtimes and GPU driver mappings**, not just the renderer code (shadow is Python). CPU values below 1% are near the 10 ms sampling resolution, and totals may differ from the sum of the displayed components by rounding.
- shadow's root mode took ~1.3 s to start on its first run; later runs ~0.7 s, and the table uses the median. Startup is launch → first frame: the first root-pixmap update for root renderers, or the first painted pixel for window renderers.

Versions: Chrysanth `7a9d235`; shadow `5939ca2`; neowall `0.11.1` (`d1a7d89`, X11 backend only).

## License

MIT — see [LICENSE](LICENSE).

---

<div align="center">

</> with <3 by [akai_hana](https://github.com/akai-hana)

</div>
