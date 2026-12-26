<div align="center">

# Chrysanth【菊】

<p><strong>A lightweight X11 wallpaper shader renderer.</strong></p>

![Chrysanth running an animated shader as a desktop wallpaper](https://github.com/akai-hana/assets/blob/d1593f11eafa6a76944396aae454130d3071923b/demos/chrysanth.gif)

</div>

---

## Contents

- [About Chrysanth](#about-chrysanth)
  - [Features](#features)
- [Requirements](#requirements)
- [Build](#build)
- [Usage](#usage)
  - [Shader support](#shader-support)
  - [Switching and reloading shaders](#switching-and-reloading-shaders)
- [Config](#config)
  - [Options](#options)
  - [Window rules and pausing](#window-rules-and-pausing)
  - [Dynamic resolution scaling](#dynamic-resolution-scaling)
- [How it works](#how-it-works)
- [Benchmarks](#benchmarks)
- [License](#license)

---

## About Chrysanth

Chrysanth is an X11 wallpaper shader renderer that lets you use a live GLSL shader as your desktop wallpaper.

It renders directly to the X11 root window pixmap, so rendering stays entirely on the GPU.

### Features

- **Automatic pausing:** stops rendering while a fullscreen or maximized window covers the desktop, while the X screensaver is on, or while the monitor is blanked.
- **Window rules:** keep chosen applications from pausing the wallpaper, or stop your compositor while a chosen game is fullscreen.
- **Flexible configuration:** pick a random shader on launch, and wrap Chrysanth or start a compositor with your own commands.
- **Smart rendering:** static shaders are drawn once and then sit idle, and shaders whose only changing input is `iDate` refresh once per second. Optional [dynamic resolution scaling](#dynamic-resolution-scaling) helps heavy shaders keep up.
- **Live reload:** saving the shader file reloads it.
- **Shader support:** plain `.frag` files and single-pass Shadertoy shaders.

---

## Requirements

- Linux with an X11 session
- OpenGL 3.3
- For window-based pausing, a window manager that supports EWMH hints

---

## Build

On Debian/Ubuntu, the build dependencies are `build-essential libx11-dev libxrandr-dev libxext-dev libxfixes-dev libxss-dev libgl1-mesa-dev`. Tests also use `xserver-xephyr`, `x11-utils`, and `x11-xserver-utils`.

```sh
# Download
git clone https://github.com/akai-hana/Chrysanth
cd Chrysanth

# Build
make

# Install (optional)
sudo make install # binary to /usr/local/bin, example config and shaders to /usr/local/share/chrysanth
make install PREFIX=$HOME/.local # the same, without root
make install-config # config and shaders to ~/.config/chrysanth/ (set `shader` there)
make test # unit and smoke tests; set CHRYSANTH_TEST_X=1 for X integration tests
make test-sanitize # same tests under AddressSanitizer and UndefinedBehaviorSanitizer
```

`make test` never uses the current desktop for X integration tests: with `CHRYSANTH_TEST_X=1` it runs them in a nested Xephyr display and skips them if one cannot start. For a headless run, start a parent server first: `CHRYSANTH_TEST_X=1 xvfb-run -a -s "-screen 0 640x480x24 +extension GLX +extension RANDR" make test`.

`make install` does not set up your own config: Chrysanth does not look for one in `/usr/local/share/chrysanth`. Run `make install-config` too.

`make install-config` preserves an existing config and `shaders/` directory; pass `FORCE=1` to replace them.

---

## Usage

```sh
chrysanth -f shader.frag [options]
chrysanth -f path/to/shaders/ [options] # random .frag from the directory
```

You can set the shader and other options in Chrysanth's config (`~/.config/chrysanth/chrysanth.conf`) or pass them on the command line.

Run `chrysanth --help` (`-h`) to see all available options.

### Shader support

- **Plain shaders** (with their own `main`) are compiled as written. Use the uniforms `time` and `resolution`, or their Shadertoy names.
- **Shadertoy shaders** (with `mainImage` and no `main`) get the Shadertoy uniforms and a wrapper added automatically.
- **Not supported:** `iChannel` inputs (textures, buffers, audio) and multipass shaders. `iMouse` is always zero.

### Switching and reloading shaders

Saving the current shader file reloads it, as does sending Chrysanth `SIGUSR1`. If the new version fails to compile, the previous one keeps running.

To switch to another shader, run Chrysanth again. It replaces the running instance and leaves a running compositor alive.

> [!WARNING]
> The old instance is closed before the new shader is compiled. If the new shader does not compile, no instance is left running.

---

## Config

The included `chrysanth.conf` is the author's personal setup, so review it before use. Among other things, it starts `picom`, sets `DRI_PRIME=1`, and stops the compositor while Firefox is fullscreen.

A minimal config:

```ini
shader = shaders/milk-bag/iso.frag
fps = 30
```

Chrysanth looks for `chrysanth.conf` in `$XDG_CONFIG_HOME/chrysanth/` (by default `~/.config/chrysanth/`), then next to the binary, so a cloned repo can be self-contained. Relative shader paths in the config are resolved against the config file's directory; paths given on the command line are relative to the current directory.

You can also point to a config file with `chrysanth -c file.conf`. Explicit config paths must name a readable regular file; unreadable or non-regular default candidates are skipped instead.

Command-line options override the config file, except window rule lists, which are added to it.

### Options

| Option | Config key | Description |
|---|---|---|
| `-f` | `shader` | Shader file, or a directory to pick from at random |
| `-s` | `speed` | Animation speed multiplier (default 1) |
| `-r` | `scale` | Render scale, above 0 and up to 1 (default 1) |
| `-F` | `fps` | Target frame rate, 0.01 to 1000 (default 30) |
| `-D` | `dynamic_scale` | Automatic resolution scaling, `on` or `off` (default `off`) |
| `-T` | `time_wrap` | Reset shader time every n seconds, for long-running sessions |
| `-k` | `fullscreen_pause_exceptions` | Windows that do not pause rendering |
| `-K` | `fullscreen_kill_compositor` | Fullscreen windows that stop the compositor |
| `-B` | `fullscreen_kill_compositor_borderless` | Borderless games that stop the compositor |
| `-C` | `compositor` | Command that starts and restarts the compositor |
| `-N` | `compositor_process` | Compositor process name; needed when `-C` uses a shell or a command it cannot safely parse (default `picom`) |
| `-W` | `wrapper` | Run Chrysanth under `env`, for example `DRI_PRIME=1` |
| `-c` | | Config file to use |
| `-q` | | Print only warnings and errors |

### Window rules and pausing

Rendering pauses when the **active** window is opaque and either:

- fullscreen and covering the whole X screen, or
- maximized and covering at least 95% of it, leaving room for a panel or small gaps.

On multi-monitor setups the X screen spans all monitors, so a window that is fullscreen on only one of them does not pause rendering or trigger `-K`.

Rendering also pauses while the X screensaver is on or DPMS has blanked the monitor. A screen locker started by hand may not be detected until the monitor blanks.

| Option | Matches | Effect |
|---|---|---|
| `-k` | `WM_CLASS` (either of its two strings) | The window does not pause rendering |
| `-K` | `WM_CLASS` or window title | While fullscreen, pauses rendering and stops the compositor |
| `-B` | `WM_CLASS` | While covering at least 95% of the screen, pauses rendering and stops the compositor |

`-K` and `-B` take priority over `-k`. Lists are comma-separated, and `*` and `?` work as wildcards.

`-B` is for games that run in borderless mode: a plain window sized to the screen, without `_NET_WM_STATE_FULLSCREEN` (osu!lazer's default). It applies only to the windows you list, including when they are merely maximized.

If `-C` uses a shell, shell syntax or expansions, or an unknown wrapper option, Chrysanth refuses to guess the process name and warns; name it with `-N` instead.

The compositor is restarted once the window that stopped it no longer meets the condition or loses focus.

Tip: to get the `WM_CLASS`/`WM_NAME` of a window (to configure exceptions), run the following command and click the window:

```sh
xprop | grep -E "WM_CLASS|WM_NAME"
```

### Dynamic resolution scaling

`dynamic_scale` (or `-D on`) keeps animated shaders smooth by automatically lowering the render scale when the shader cannot keep up with the target FPS, and raising it back toward `scale` when there is headroom. It is off by default, never drops below 10% of the screen's width and height, and is only applied to shaders that animate over time.

---

## How it works

Chrysanth is lightweight on CPU/RAM resources because frames stay entirely on the GPU.

Some alternative X11 root-wallpaper renderers draw to an offscreen buffer, read it back to the CPU, and upload it over the X socket. Chrysanth skips all of that: it binds the root pixmap as a GLX drawable and renders straight into it. No pixel data is read back to the CPU or sent over the X socket. Below full scale, the frame is upscaled with a copy on the GPU, and without a compositor the X server is asked to repaint the root window each frame.

Your compositor (such as picom) can treat Chrysanth just like any regular wallpaper, because it already composites windows against the same pixmap Chrysanth renders into.

---

## Benchmarks

On the test machine described below, Chrysanth's renderer plus X server cost stayed under 1% of one CPU core: about 5.5× lower than neowall, 9× lower than shadow's window mode, and roughly 97× lower than shadow's root mode (client and Xwayland columns; ratios are approximate at values this small). The difference comes from skipping the readback and upload: shadow's root mode moves a 1920×1080×4 B frame from the GPU to the CPU and then over the X socket 60 times a second (~500 MB/s), while Chrysanth renders into the pixmap the compositor already uses.

| Renderer | Presentation | FPS | Client CPU | Xwayland CPU | sway CPU | Total CPU | RSS | Startup |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| **Chrysanth** | direct GLX into the root pixmap | 60.1 | 0.3% | 0.3% | 0.1% | **0.8%** | 55 MB | 0.06 s |
| shadow `-m root` | GPU→CPU readback + `XPutImage` every frame | 59.9 | 39.1% | 18.9% | 0.3% | **58.3%** | 130 MB | 0.7 s |
| shadow `-m background` | GLFW window | 59.9 | 4.4% | 0.9% | 1.0% | **6.2%** | 112 MB | 0.8 s |
| neowall (X11) | EGL window | 63.4 | 2.2% | 1.1% | 0.8% | **4.1%** | 67 MB | 0.14 s |

<details>
<summary><b>Test setup and methodology</b></summary>
<br>

All renderers were measured headless on a dedicated Xwayland display (`:1`), backed by a 1920×1080 sway output, running the same shader. The shader is deliberately cheap (an animated cosine palette), so the result is dominated by each renderer's presentation pipeline rather than by GPU shading. The machine is an AMD Ryzen 9 6900HX with a Radeon 680M iGPU, Mesa 26.3.1, Xwayland 24.1.15, sway 1.12, and Linux 7.2.15.

Each value is the median of 3 runs (5 s warmup, 10 s measurement). CPU is the percentage of one core; RSS is the peak of the renderer's process tree. Frames were counted at the X server, not taken from each application's own counter: one `_XROOTPMAP_ID` PropertyNotify per frame for root renderers, and one XDamage notification per frame for window renderers. The X-level counts agreed with the applications' own frame counters (shadow: 60.0 FPS, neowall: 62.3 FPS) within 2%.

</details>

<details>
<summary><b>Benchmark shader</b></summary>
<br>

```glsl
void mainImage(out vec4 fragColor, in vec2 fragCoord) {
    vec2 uv = fragCoord / iResolution.xy;
    vec3 c = 0.5 + 0.5 * cos(iTime + uv.xyx * vec3(2.0, 3.0, 4.0));
    fragColor = vec4(c, 1.0);
}
```

shadow used the equivalent plain GLSL form, with `uniform vec2 resolution`, `uniform float time` and `out vec4 diffuseColor`.

</details>

<details>
<summary><b>Caveats and versions</b></summary>
<br>

- **Xwayland does not composite the X root** in rootless mode: the root renderers produced their pixmaps but they were not scanned out, so sway's CPU is near zero for them. On a real composited desktop the compositor would add a full-screen pass for both; the client and X server columns are the directly comparable part.
- **neowall was not capped** at 60 FPS: its explicit frame limiter misbehaved on this headless output, so it free-ran at ~63 FPS (its own counter said 62.3). It is also a window-mode renderer; its root-pixmap update is throttled to 1 Hz for Conky-style tools.
- **RSS includes language runtimes and GPU driver mappings**, not just the renderer code (shadow is Python). CPU values below 1% are near the 10 ms sampling resolution, and totals may differ from the sum of the displayed components by rounding.
- shadow's root mode took ~1.3 s to start on its first run; later runs ~0.7 s, and the table uses the median. Startup is launch → first frame: the first root-pixmap update for root renderers, or the first painted pixel for window renderers.

**Versions**: Chrysanth `7a9d235`; shadow `5939ca2`; neowall `0.11.1` (`d1a7d89`, X11 backend only).

</details>

---

## License

Chrysanth is licensed under the MIT License. See [`LICENSE`](LICENSE).

---

<div align="center">

</> w/ <3 @ [akai_hana](https://github.com/akai-hana)

</div>
