# brwsr

A minimal, modern, secure, scalable, async non-blocking HTML web browser written in C++20—scaling cleanly from ultra-low-voltage (ULV) smart watches, smartphones, and tablets up to desktops and workstations—designed alongside [`krnl`](https://github.com/rxrbln/krnl) and [`rivr`](https://github.com/rxrbln/rivr).

Copyright (C) 2026 René Rebe <rene@exactco.de>  
Licensed under the GNU General Public License, version 2.

## Design Principles

- **Modern Latest Web Standards First:** Target current, clean web standards first (HTML5, CSS3/4 Flexbox, Grid, Custom Properties, modern selectors, ES6+ JS/DOM, HTTP/1.1+TLS 1.3, UTF-8 everywhere). Legacy quirks-mode / old-school HTML backward-compatibility fallbacks come strictly later and never bloat or slow down the modern fast path.
- **Standards-Conformant & Zero Site-Specific Hacks:** Every capability must be implemented cleanly, readably, scalably, and performantly per the relevant W3C/WHATWG/ECMA/IETF specifications so it is future-proof across the open web. Never add quick workarounds, URL/domain checks, or site-specific DOM/JSON/CSS hacks.
- **Minimalism, Dynamic Allocation & Performance:** Keep the codebase small, dependency-free at its core, cache-friendly, and fast with tight algorithmic complexity ($O(1)$ ID/node/box/event indices, memoized layout intrinsics, COW styles, dirty-band GPU uploads). Avoid arbitrary static size caps (e.g., fixed script/AST/body/buffer/tile limits); dynamically allocate and scale cleanly with available system memory and display dimensions (failing only on genuine OOM or specification-mandated bounds). Reuse and extend `krnl`'s freestanding UTF-8 (`abi/utf8.h`), byte-order (`abi/endian.h`), compression (`common/decompress.h` for DEFLATE/zlib/gzip/Zstandard), cryptography (`crypto/` for X25519 + AES-GCM + ChaCha20-Poly1305 + SHA-256 TLS 1.3), native image codecs (`common/image_png.h`, `common/image_jpeg.h`, `common/image_jxl.h`, `common/image_gif.h`, `common/image_webp.h` with lossy VP8 + lossless VP8L + VP8X/ALPH), and non-FreeType TrueType font rasterizer (`common/ttf_font.h`), together with `rivr`'s native SSA optimizing JIT (`librivr-host.a` + embeddable `examples/vm/jsjit.cc`).
- **Async, Non-Blocking & Multi-Threaded Architecture:** Keep the UI/compositor main thread strictly dedicated to input multiplexing, smooth scrolling/zooming, and GPU/SW frame presentation so interaction stays responsive even during heavy page loads, script execution, or network stalls. Run page parsing, style/layout, JS execution (with frame-budgeted interactive timer ticks), and network/subresource fetching asynchronously on background engine and worker threads, publishing immutable zero-copy `DisplayList` snapshots to the compositor.
- **Security & Memory Safety by Default:** Enforce strict TLS certificate & hostname verification (`SSL_VERIFY_PEER` + `SSL_set1_host` and TLS 1.3 handshake/HMAC verification), block cross-scheme `http(s)`→`file://` transitions, prevent HTTP/WebSocket CRLF header smuggling and cross-site/TLD cookie poisoning, use CSPRNG for WebSocket masking & crypto, validate all untrusted network/media/font/WebGL/Wasm bounds and parser recursion depths, and avoid raw dangling pointers or unchecked integer overflows.
- **Scaling from ULV Smart Watches to Desktops:** Scale cleanly across the entire device spectrum—from resource-constrained ultra-low-voltage (ULV) smart watches and wearables (tiny viewports, low power/RAM footprint, zero-dep freestanding builds) through smartphones and tablets (HTML5 `<meta name="viewport">`, responsive `devicePixelRatio`/HiDPI & `srcset`, snappy inertial touch scrolling, overscroll rubber-banding, pinch/double-tap GPU zoom, W3C Pointer/Touch & `pointer: coarse`/`hover: none` media queries) up to multi-core HiDPI desktops and workstations (dynamic tile caches, full OpenGL/WebGL 2.0 compositing, parallel subresource pipelines).
- **GPU-Based & CPU-JIT Rendering:** Compile layout into a flat `DisplayList` driven by a GPU-accelerated OpenGL/Vulkan compositor/renderer (Linux OpenGL and `krnl/gpu/gl`) alongside a deterministic software 2D rasterizer that can leverage `rivr`'s native SSA/SIMD CPU JIT for hot pixel/compositing/blending paths and headless verification.
- **Big-Endian & Any-CPU ISA Portability:** Every component (networking, TLS, image/font codecs, layout, pixel formats, GPU uploads, and `rivr` JIT backends) must be endian-safe and work on big-endian as well as little-endian systems across any CPU ISA (`x86_64`, `x86`, `aarch64`, `arm`, `riscv64`, `ppc`, `ppc64`, `ppc64le`, `mips`, `mips64`, `sparc64`, etc.). Fixed-width types (`uint8_t`..`uint64_t`) and `krnl/include/abi/endian.h` handle all wire/on-disk byte conversions explicitly; pixel buffers are defined per byte in memory (`RGBA8`) with no host-endian word aliasing.
- **Dual Target from Day One:** Builds natively on Linux hosts (`SDL2` + `OpenGL` + `FreeType` + `OpenSSL`, all toggleable) and cross-builds for `krnl` user space (`wm-srv`, `libGL`, `/net`).

## Architecture

- `src/core/`: UTF-8/ASCII helpers (`krnl/include/abi/utf8.h`), CSS Color 4 parser, WHATWG-compatible URL parser/resolver.
- `src/net/`: HTTP/1.1 & RFC 9113 HTTP/2 (ALPN `h2` + RFC 7541 HPACK static/dynamic/Huffman) client with response cache, cookies, parallel `fetch_batch`, chunked transfer, gzip/deflate/zstd (`krnl/user/common/decompress.h`), RFC 6455 WebSocket (`ws://`/`wss://`), WHATWG Server-Sent Events (`EventSource`), W3C Web Cryptography (`crypto.subtle` SHA-1/256/384/512, HMAC, AES-GCM, AES-CTR, PBKDF2 built on `krnl/include/crypto/`), `file://`, `data:`, `about:`, and TLS 1.3.
- `src/html/`: HTML5 tokenizer, entity decoder, tree builder, `<include-fragment>` resolution, nested `<iframe>` browsing contexts, and live mutable DOM tree.
- `src/css/`: CSS3/4 parser (Tailwind backslash escapes, CSS Nesting, `@layer`, `@supports`, `@container`, `@keyframes`, `@font-face`, `@media` Level 4 range & `prefers-color-scheme`), selector engine (`:is`, `:where`, `:not`, `:defined`, `:dir`, `:nth-*`), specificity cascade, `calc()`/`min()`/`max()`/`clamp()`, CSS gradients (`linear-gradient`/`radial-gradient`), 2D `transform`/`filter`, `@keyframes` animations, logical properties, custom properties (`var(--*)`), and HTML5 UA stylesheet.
- `src/layout/`: Block, Inline + word-wrapping + `text-indent`, Floats + `clear` + BFC containment, Flexbox, CSS Grid (`grid-auto-flow: column`, spans, `repeat(auto-fit/fill)`), Tables, `aspect-ratio`, `object-fit`, relative/absolute/fixed positioning, inline `<svg>`, interactive form controls, `<audio>`/`<video>`/`<canvas>`/`<iframe>` replaced elements, and hit testing.
- `src/gfx/`: Viewport-independent layered `DisplayList`, overscanned LRU vertical `TileCache` (512px bands, directional pre-rendering), CSS 2.1 Appendix E Painter, Font engine (`krnl/user/common/ttf_font.h` + native WOFF 1.0 unpacker + built-in scalable bitmap fallback), native SVG 1.1/2 vector rasterizer (`src/gfx/svg.{h,cc}` with `<text>`, `<clipPath>`, `getBBox()`), pixel-backed `<canvas>` 2D (`CanvasRenderingContext2D`) & WebGL 1.0 (`WebGLRenderingContext`), image codec facade (`krnl/lib/media/` PNG/JPEG/JXL/GIF/WebP/BMP/PNM/QOI), fast software 2D rasterizer, and batched OpenGL GPU compositor.
- `src/media/`: Shared `<audio>` & `<video>` playback, capture, live streaming, and conferencing engine built on system-wide `krnl/lib/media/` (WAV/MP4/fMP4/WebM/Ogg/IVF/FLAC/MJPEG/Annex-B demuxers; PCM/G.711/IMA-ADPCM/FLAC/**AAC-LC**/**Opus** audio decoders; Raw/MJPEG/VP8/**H.264 AVC**/**VP9**/**AV1** video decoders; V4L2 camera, audio & screen capture; real-time H.264/AAC/Opus/MJPEG encoders + FLV/WebM/fMP4 muxers; RTMP 1.0/RTMPS live upload publisher over `TlsStream`; WebRTC STUN/ICE, SDP JSEP, RTP/RTCP, RFC 3711 SRTP/SRTCP, DTLS-SRTP), pluggable **`rivr` SSA/SIMD JIT media DSP kernels** (`src/media/jit_dsp.{h,cc}`), interactive `<audio controls>`/`<video controls>` UI with drag-scrubbing & keyboard shortcuts, Web Audio `AudioContext`/`OfflineAudioContext`, binary streaming (`fetch().arrayBuffer()`, `ReadableStream`, `DecompressionStream`, `XHR` `arraybuffer`), dual-track `MediaSource`/`SourceBuffer` (MSE), W3C `MediaDevices`/`MediaStream`/`MediaRecorder`/`RTCPeerConnection`, and CLI `--stream-rtmp <rtmp(s)://...>` live broadcasting.
- `src/js/`: Embedded `rivr` ES6+ SSA JIT + native WebAssembly 1.0 binary parser/interpreter (`src/js/wasm.{h,cc}`), dedicated `Worker` runtimes, live scripted `<iframe>` browsing contexts (`contentWindow` Proxy, per-iframe W3C HR-Time `performance`, `document.write()`), live DOM & Web Platform bindings (`MutationObserver`, `ResizeObserver`, `IntersectionObserver`, `getBoundingClientRect`, CSSOM `getComputedStyle`, 3-phase Pointer/Mouse/Keyboard/Touch/Focus/Input/Submit events, `fetch`/`XHR`/`WebSocket`/`EventSource`, Compression Streams `DecompressionStream`, `crypto.subtle`, persistent `localStorage` & `IndexedDB`, `HTMLMediaElement`, `AudioContext`, `MediaSource`, `MediaDevices`, `MediaRecorder`, `RTCPeerConnection`, `CanvasRenderingContext2D` + `Path2D`, `WebGLRenderingContext`, `WebAssembly`).
- `src/platform/`: Thin OS window/event/audio abstraction (`platform_linux.cc` for SDL2/GL/Audio, `platform_krnl.cc` for `krnl` `wm-srv`/`libGL`).
- `src/browser/`: Interactive browser chrome (`browser.{h,cc}`) and asynchronous non-blocking UI/engine host (`async_host.{h,cc}`) with address bar, history, smooth scroll, touch gestures, pinch/double-tap zoom, hover, link, form, media control & JS event dispatch.

## Building & Testing

```sh
git submodule update --init --recursive

make              # Build rivr/build/librivr-host.a + build/brwsr
make test         # Build and run automated unit, layout, PNG, JS/DOM, and render tests
make krnl         # Cross-build native krnl user-space binary (build/krnl/x86_64/brwsr.elf)
make krnl KRNL_JS=1  # x86-64 only, build/krnl-js/x86_64/brwsr.elf
```

The optional JavaScript build embeds the x86-64 VM from `krnl/rivr`. Use the same
revision for the SDK and VM, with support for krnl job queues and single-mapped JIT code.
Run `brwsr --headless --eval "[1,2,3].join()" about:blank` to check the engine.

### Pure Dependency-Free Linux Build

```sh
make USE_SDL2=0 USE_GL=0 USE_FREETYPE=0 USE_OPENSSL=0 USE_RIVR_JS=0
```

### Windows x64 Cross-Build

See [Windows build and testing](windows/README.md) for the MinGW toolchain,
SDL2, ANGLE and OpenSSL dependencies, packaging and the offline WebGL 2 test.

### Usage

```sh
build/brwsr                                    # Open built-in about:home interactive window
build/brwsr https://example.com                # Browse a URL
build/brwsr --mobile https://www.apple.com/    # Smartphone profile (390x844, DPR 2, coarse touch, mobile UA)
build/brwsr --tablet https://www.apple.com/    # Tablet profile (820x1180, DPR 2, coarse touch, tablet UA)
build/brwsr --sw about:home                    # Force software 2D rasterizer
build/brwsr --headless --dump-png out.png https://slashdot.org/
build/brwsr --width 1280 --height 900 --scroll-y 420 --dump-png out.png https://github.com/rxrbln
build/brwsr --headless --mobile --zoom 2.0 --scroll-x 40 --scroll-y 80 --dump-png out.png https://www.apple.com/
build/brwsr --width 1280 --height 900 --dump-layout https://github.com/rxrbln
build/brwsr --headless --dump-ppm out.ppm      # Headless render to PPM image
build/brwsr --size 1024x768 --dump-bmp out.bmp about:home
build/brwsr --headless --click 190,725 --tick-frames 120 --dump-png out.png https://browserbench.org/MotionMark1.3/
build/brwsr --stream-rtmp rtmps://a.rtmps.youtube.com/live2/STREAM_KEY https://example.com
```

### Compiling for x86-64 krnl with rivr

Use a rivr build with C++20 parenthesized aggregate initialization, deduction of pointers to arrays,
constant evaluation of `memcmp`, deferred class template members, implicit moves on converting returns and correct nested conditional copies.
The pinned rivr revision predates these fixes. The host needs the krnl SDK build tools and `ld.lld`.

```sh
make -j4 krnl-rivr KRNL_RIVR=/path/to/rivr/build/rivr
```

This rebuilds all browser objects and links `build/krnl-rivr/x86_64/brwsr.elf`. The SDK uses krnl's own toolchain.

To compile the browser sources **inside krnl**, use a guest with the updated `/bin/rivr` and matching
`/lib/rivr/c` headers. Generate the script on the host from the same source list used by the cross-build.

```sh
make -s krnl-rivr-script > compile.sh
```

Copy `compile.sh`, `src/`, `krnl/include/`, `krnl/lib/`, `krnl/user/common/` and `krnl/gpu/gl/gl.h` into a writable
guest directory, keeping their relative paths. Run `sh compile.sh` there. Copy the resulting `obj/` directory
back to the host and link against the same krnl SDK.

```sh
make krnl-rivr-link KRNL_GUEST_DIR=/path/to/obj
```

The linked executable is `build/krnl-rivr/x86_64/brwsr-native.elf`. Run it on krnl with
`./brwsr-native.elf file:///work/test.html --headless --dump-layout` to inspect a local page.

### JavaScript JIT diagnostics on Windows, Linux and krnl

Each report includes the brwsr and rivr Git commits from the build checkout.
The krnl target uses the nested `krnl/rivr` revision. A checkout without Git
metadata reports `unknown`. Keep local patches alongside unstripped binaries
because the IDs describe HEAD and cannot identify uncommitted edits.

A `jit fault` line means the faulting instruction address was inside a
registered JavaScript function. It gives the function name, source label,
starting line and column, compilation tier, optimization level, `jitFast`
when enabled, executable address, byte size and offset. Source coordinates
identify the function start. Inline scripts and eval may have only a label.
The address alone cannot establish what caused the fault.

Up to eight `jit recent` lines show recent VM entries into generated code,
newest first, across all threads. Direct calls between compiled functions
and inlined calls can bypass these hooks. The registry keeps up to 2,048
emitted ranges and retires them when their runtime shuts down. A crash
during registration can report `jit registry busy`. An absent match is
inconclusive. WebAssembly, regular expressions and media JITs are outside
this JavaScript registry. Check reports for sensitive data before sharing.

With a JIT-enabled Linux browser, run
`python3 tests/jit_report.py build/brwsr` to include a hot-loop
check along with the native fault and registry tests.
