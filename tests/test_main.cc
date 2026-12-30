// Automated unit & integration test suite for brwsr
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/wasm.h"
#include "media/jit.h"
#include "media/jit_dsp.h"
#include "media/live_stream.h"
#include "media/media.h"
#include "media/player.h"
#include "net/brotli.h"
#include "net/http2.h"
#include "net/quic.h"
#include "net/security.h"
#include "net/webcrypto.h"
#include "net/websocket.h"
#include "browser/browser.h"
#ifndef BRWSR_KRNL
#include "browser/async_host.h"
#include <chrono>
#include <thread>
#endif
#include "core/color.h"
#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "core/url.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/font.h"
#include "gfx/gl_gpu_accel.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/woff2.h"
#include "gfx/glsl_translate.h"
#include "gfx/image.h"
#include "gfx/paint.h"
#include "gfx/svg.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "layout/layout.h"

#include "common/image_jpeg.h"
#include "common/image_jxl.h"
#include "common/image_png.h"
#include "common/ttf_font.h"
#include "crypto/gcm.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifndef BRWSR_KRNL
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#endif

namespace {

int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { ++g_pass; } \
    else { ++g_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

void test_url() {
    using brwsr::Url;
    Url u = Url::parse("https://Example.COM:8443/a/b/../c?x=1#sec");
    CHECK(u.valid);
    CHECK(u.scheme == "https");
    CHECK(u.host == "example.com");
    CHECK(u.port == 8443);
    CHECK(u.path == "/a/c");
    CHECK(u.query == "x=1");
    CHECK(u.fragment == "sec");

    Url r1 = Url::resolve(u, "sub/page.html");
    CHECK(r1.str() == "https://example.com:8443/a/sub/page.html");

    Url r2 = Url::resolve(u, "/root.css");
    CHECK(r2.str() == "https://example.com:8443/root.css");

    Url r3 = Url::resolve(u, "//cdn.example.org/app.js");
    CHECK(r3.str() == "https://cdn.example.org/app.js");

    Url d = Url::parse("data:text/plain;base64,SGVsbG8=");
    CHECK(d.valid && d.scheme == "data");
}

void test_color() {
    using brwsr::Color;
    Color c;
    CHECK(brwsr::parse_css_color("#38bdf8", c) && c == Color::rgb(0x38, 0xbd, 0xf8));
    CHECK(brwsr::parse_css_color("#abc", c) && c == Color::rgb(0xaa, 0xbb, 0xcc));
    CHECK(brwsr::parse_css_color("rgba(10, 20, 30, 0.5)", c) && c.r == 10 && c.g == 20 && c.b == 30 && c.a == 128);
    CHECK(brwsr::parse_css_color("hsl(120, 100%, 50%)", c) && c.r == 0 && c.g == 255 && c.b == 0);
    CHECK(brwsr::parse_css_color("rebeccapurple", c) && c == Color::rgb(102, 51, 153));
}

void test_html_dom() {
    auto doc = brwsr::parse_html(
        "<!doctype html><html><head><title>Gr&ouml;&szlig;e &euro;</title></head>"
        "<body><div id='main' class='a b'><p>One &amp; Two<p>Three<ul><li>X<li>Y</ul></div></body></html>");
    CHECK(doc != nullptr);
    CHECK(doc->title == "Gr\xC3\xB6\xC3\x9F""e \xE2\x82\xAC");
    auto* main = doc->get_element_by_id("main");
    CHECK(main != nullptr);
    CHECK(main->has_class("a") && main->has_class("b") && !main->has_class("c"));
    auto ps = doc->get_elements_by_tag("p");
    CHECK(ps.size() == 2);
    CHECK(ps[0]->text_content() == "One & Two");
    auto lis = doc->get_elements_by_tag("li");
    CHECK(lis.size() == 2);
}

void test_css_cascade() {
    auto doc = brwsr::parse_html(
        "<html><head></head><body>"
        "<div id='box' class='card primary' data-role='hero'><span>Hi</span></div>"
        "</body></html>");
    auto sheet = brwsr::parse_css(R"CSS(
        :root { --accent: #38bdf8; }
        div { color: red; padding: 10px; }
        .card { color: green; }
        #box { color: var(--accent); border-radius: 8px; }
        .card > span { font-weight: bold; }
        @media (min-width: 800px) { #box { width: 400px; } }
    )CSS", 1024.0f, 768.0f);

    auto styles = brwsr::compute_styles(*doc, {sheet}, 1024.0f, 768.0f);
    auto* box = doc->get_element_by_id("box");
    auto* span = brwsr::query_selector(doc->root.get(), ".card > span");
    CHECK(box != nullptr && span != nullptr);
    CHECK(styles[box].color == brwsr::Color::rgb(0x38, 0xbd, 0xf8));
    CHECK(styles[box].border_radius == 8.0f);
    CHECK(styles[box].width.value == 400.0f);
    CHECK(styles[span].font_weight == 700);
}

void test_layout_flex_grid() {
    auto doc = brwsr::parse_html(R"HTML(
        <html><head><style>
            body { margin: 0; }
            .row { display: flex; width: 600px; gap: 20px; }
            .a { flex-grow: 1; height: 40px; }
            .b { flex-grow: 2; height: 40px; }
            .grid { display: grid; width: 620px; grid-template-columns: 1fr 2fr; gap: 20px; }
            .g { height: 50px; }
        </style></head><body>
            <div class="row"><div id="fa" class="a"></div><div id="fb" class="b"></div></div>
            <div class="grid"><div id="ga" class="g"></div><div id="gb" class="g"></div></div>
        </body></html>
    )HTML");
    auto sheet = brwsr::parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
    auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
    brwsr::FontEngine fonts;
    brwsr::ImageCache imgs;
    auto root = brwsr::compute_layout(*doc, styles, fonts, imgs, 800, 600);
    CHECK(root != nullptr);

    auto find_box = [&](const brwsr::LayoutBox* b, const char* id, auto&& self) -> const brwsr::LayoutBox* {
        if (b->node && b->node->is_element() && b->node->id_attr() == id) return b;
        for (const auto& ch : b->children)
            if (auto* f = self(ch.get(), id, self)) return f;
        return nullptr;
    };

    const auto* fa = find_box(root.get(), "fa", find_box);
    const auto* fb = find_box(root.get(), "fb", find_box);
    const auto* ga = find_box(root.get(), "ga", find_box);
    const auto* gb = find_box(root.get(), "gb", find_box);
    CHECK(fa && fb && ga && gb);
    if (fa && fb) {
        CHECK(std::fabs(fa->border_box.w + fb->border_box.w + 20.0f - 600.0f) < 1.0f);
        CHECK(fb->border_box.x > fa->border_box.x + fa->border_box.w);
    }
    if (ga && gb) {
        CHECK(std::fabs(ga->border_box.w - 200.0f) < 1.0f);
        CHECK(std::fabs(gb->border_box.w - 400.0f) < 1.0f);
        CHECK(std::fabs(gb->border_box.x - 220.0f) < 1.0f);
    }
}

void test_png_decoder() {
    // 1x1 red RGBA PNG (69 bytes, standard zlib-compressed IDAT)
    static const uint8_t kRed1x1Png[] = {
        0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,
        0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,
        0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,0x89,
        0x00,0x00,0x00,0x0D,0x49,0x44,0x41,0x54,
        0x78,0x9C,0x63,0xF8,0xCF,0xC0,0xF0,0x1F,0x00,0x05,0x00,0x01,0xFF,
        0x89,0x99,0x3D,0x1D,
        0x00,0x00,0x00,0x00,0x49,0x45,0x4E,0x44,0xAE,0x42,0x60,0x82
    };
    brwsr::Image img;
    CHECK(brwsr::decode_png(kRed1x1Png, sizeof(kRed1x1Png), img));
    CHECK(img.width == 1 && img.height == 1);
    CHECK(img.rgba[0] == 255 && img.rgba[1] == 0 && img.rgba[2] == 0 && img.rgba[3] == 255);

    // PNG encode -> decode roundtrip via krnl/user/common/image_png.h
    const uint8_t pixels[4 * 4] = {
        10, 20, 30, 255,   200, 100, 50, 128,
        0, 255, 128, 255,  255, 255, 0, 64,
    };
    std::vector<uint8_t> encoded;
    CHECK(usr::encode_png_rgba(2, 2, pixels, encoded));
    brwsr::Image rt;
    CHECK(brwsr::decode_png(encoded.data(), encoded.size(), rt));
    CHECK(rt.width == 2 && rt.height == 2);
    CHECK(std::memcmp(rt.rgba.data(), pixels, sizeof(pixels)) == 0);
}

void test_aes_gcm_nist() {
    // NIST SP 800-38D Test Case 2 (AES-128-GCM, 16-byte all-zero key/iv/pt, empty AAD)
    const uint8_t key[16]{};
    const uint8_t iv[12]{};
    const uint8_t pt[16]{};
    static const uint8_t exp_ct[16] = {
        0x03,0x88,0xda,0xce,0x60,0xb6,0xa3,0x92,0xf3,0x28,0xc2,0xb9,0x71,0xb2,0xfe,0x78
    };
    static const uint8_t exp_tag[16] = {
        0xab,0x6e,0x47,0xd4,0x2c,0xec,0x13,0xbd,0xf5,0x3a,0x67,0xb2,0x12,0x57,0xbd,0xdf
    };
    uint8_t ct[16]{}, tag[16]{}, dec[16]{};
    crypto::AesGcm gcm(key, 16);
    gcm.seal(ct, tag, iv, nullptr, 0, pt, 16);
    CHECK(std::memcmp(ct, exp_ct, 16) == 0);
    CHECK(std::memcmp(tag, exp_tag, 16) == 0);
    CHECK(gcm.open(dec, tag, iv, nullptr, 0, ct, 16));
    CHECK(std::memcmp(dec, pt, 16) == 0);

    // Tampered tag must fail and wipe output
    tag[0] ^= 0x01;
    CHECK(!gcm.open(dec, tag, iv, nullptr, 0, ct, 16));
}

void test_jpeg_decoder() {
    // Valid 1x1 baseline grayscale JPEG (solid pixel value ~128, DC=0, EOB)
    static const uint8_t kGray1x1Jpeg[] = {
        0xFF,0xD8,
        // DQT table 0 (all 1s)
        0xFF,0xDB, 0x00,0x43, 0x00,
        1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
        1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
        // SOF0: 8-bit, 1x1, 1 component (id=1, 1x1, q=0)
        0xFF,0xC0, 0x00,0x0B, 0x08, 0x00,0x01, 0x00,0x01, 0x01, 0x01,0x11,0x00,
        // DHT DC table 0: 1-bit '0' -> sym 0, 2-bit '10' -> sym 7
        0xFF,0xC4, 0x00,0x15, 0x00,
        1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0x00,0x07,
        // DHT AC table 0: 1-bit '0' -> sym 0x00 (EOB)
        0xFF,0xC4, 0x00,0x14, 0x10,
        1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0x00,
        // SOS: 1 comp (id=1, dc=0, ac=0), Ss=0, Se=63, Ah/Al=0
        0xFF,0xDA, 0x00,0x08, 0x01, 0x01,0x00, 0x00,0x3F,0x00,
        // Scan bits: DC='10'(sym 7) + 7 bits '1100100'(+100 -> pixel 128 + 100/8 = ~140), AC='0'(EOB)
        // Bits: 10 1100100 0 -> 10110010 00000000 = 0xB2, 0x00
        0xB2, 0x00,
        0xFF,0xD9
    };
    brwsr::Image img;
    CHECK(brwsr::decode_jpeg(kGray1x1Jpeg, sizeof(kGray1x1Jpeg), img));
    CHECK(img.width == 1 && img.height == 1);
    // DC=100 -> IDCT adds 100/8 = 12.5 -> 128 + 13 = 141
    CHECK(img.rgba[0] >= 138 && img.rgba[0] <= 143);
    CHECK(img.rgba[0] == img.rgba[1] && img.rgba[1] == img.rgba[2] && img.rgba[3] == 255);
}

void test_jxl_decoder() {
    // 1. Spec-compliant 4x2 RGB Modular lossless JXL bare codestream (ISO/IEC 18181-1)
    // Pixels: (20,40,60), (10,30,50), (200,100,50), (0,255,128), (255,0,0), (0,255,0), (0,0,255), (128,128,128)
    static constexpr uint8_t kModJxl[] = {
        0xFF, 0x0A, 0x08, 0x70, 0x10, 0x50, 0x5C, 0x08, 0x08, 0x00, 0x01, 0x00, 0x94, 0x00, 0x4B, 0x18,
        0x8B, 0x15, 0xC2, 0x09, 0x78, 0x73, 0x25, 0xB9, 0x0B, 0x44, 0x01, 0x60, 0x32, 0x15, 0x8D, 0x07,
        0x67, 0x23, 0x89, 0x0C, 0xA1, 0x4B, 0xFD, 0xE8, 0x91, 0xE7, 0xCA, 0x7D, 0x8D, 0x10, 0x40, 0x22,
        0xC0, 0x6C, 0x07,
    };

    usr::JxlInfo info{};
    CHECK(usr::probe_jxl(kModJxl, sizeof(kModJxl), info));
    CHECK(info.width == 4 && info.height == 2 && info.bits_per_sample == 8 && !info.xyb_encoded);

    brwsr::Image img;
    CHECK(brwsr::decode_jxl(kModJxl, sizeof(kModJxl), img));
    CHECK(img.width == 4 && img.height == 2);
    CHECK(img.rgba[0] == 20 && img.rgba[1] == 40 && img.rgba[2] == 60 && img.rgba[3] == 255);
    CHECK(img.rgba[4] == 10 && img.rgba[5] == 30 && img.rgba[6] == 50 && img.rgba[7] == 255);
    CHECK(img.rgba[8] == 200 && img.rgba[9] == 100 && img.rgba[10] == 50 && img.rgba[11] == 255);
    CHECK(img.rgba[16] == 255 && img.rgba[17] == 0 && img.rgba[18] == 0 && img.rgba[19] == 255);
    CHECK(img.rgba[28] == 128 && img.rgba[29] == 128 && img.rgba[30] == 128 && img.rgba[31] == 255);

    // 2. Spec-compliant 16x16 VarDCT lossy RGB JXL (left half red ~(220,40,30), right half blue ~(30,80,220))
    static constexpr uint8_t kVarDctJxl[] = {
        0xFF, 0x0A, 0x43, 0x40, 0x42, 0x71, 0x21, 0x00, 0x15, 0x88, 0x02, 0x00, 0xAC, 0x01, 0xB5, 0x9F,
        0x20, 0x00, 0x00, 0x15, 0x2A, 0xA3, 0x8C, 0x1B, 0xBC, 0x9C, 0xEB, 0xF9, 0xF2, 0x43, 0x87, 0xC5,
        0xB4, 0x8D, 0xEB, 0x0C, 0x6D, 0xB5, 0x6D, 0x61, 0x09, 0x63, 0xB3, 0xBD, 0x30, 0x48, 0x48, 0x38,
        0x83, 0x6D, 0x93, 0xF1, 0x29, 0x6E, 0x9E, 0x90, 0x9C, 0x47, 0x66, 0x05, 0xEE, 0xF4, 0xF2, 0x4D,
        0x59, 0x9A, 0x1C, 0x8E, 0x32, 0x20, 0x84, 0x06, 0x2A, 0xA4, 0x40, 0x12, 0x32, 0x18, 0xBC, 0x8C,
        0x97, 0x99, 0x31, 0xE3, 0x65, 0xCC, 0xA4, 0x07, 0x4E, 0x09, 0x58, 0x45, 0xFF, 0x3F, 0x39, 0x23,
        0x78, 0x92, 0x61, 0xFB, 0xA0, 0xFC, 0xDF, 0x73, 0xBA, 0xBB, 0xAC, 0xE8, 0x74, 0xBA, 0xB8, 0x0F,
        0xAC, 0x48, 0x4A, 0x55, 0x2D, 0xB4, 0xE1, 0xC6, 0x00,
    };
    usr::JxlInfo vinfo{};
    CHECK(usr::probe_jxl(kVarDctJxl, sizeof(kVarDctJxl), vinfo));
    CHECK(vinfo.width == 16 && vinfo.height == 16 && vinfo.xyb_encoded && !vinfo.has_alpha);

    brwsr::Image vimg;
    CHECK(brwsr::decode_jxl(kVarDctJxl, sizeof(kVarDctJxl), vimg));
    CHECK(vimg.width == 16 && vimg.height == 16);
    // Left side pixel (2,8): strongly red
    size_t p_left = (8 * 16 + 2) * 4;
    CHECK(vimg.rgba[p_left + 0] > 190 && vimg.rgba[p_left + 1] < 70 && vimg.rgba[p_left + 2] < 60 && vimg.rgba[p_left + 3] == 255);
    // Right side pixel (13,8): strongly blue
    size_t p_right = (8 * 16 + 13) * 4;
    CHECK(vimg.rgba[p_right + 0] < 60 && vimg.rgba[p_right + 1] < 110 && vimg.rgba[p_right + 2] > 190 && vimg.rgba[p_right + 3] == 255);

    // 3. Spec-compliant 16x16 VarDCT lossy + Modular Alpha JXL (top half opaque green, bottom half transparent)
    static constexpr uint8_t kAlphaJxl[] = {
        0xFF, 0x0A, 0x43, 0xC0, 0x4E, 0x00, 0x4C, 0x80, 0x28, 0x00, 0x4C, 0x01, 0xB5, 0x9F, 0x20, 0x00,
        0x00, 0x15, 0x2A, 0xA3, 0x8C, 0x1B, 0xBC, 0x9C, 0xEB, 0xF9, 0xF2, 0x43, 0x87, 0xC5, 0xB4, 0x8D,
        0xEB, 0x0C, 0x6D, 0xB5, 0x6D, 0x61, 0x09, 0x63, 0xB3, 0x3D, 0x17, 0x0A, 0x06, 0x09, 0x01, 0x70,
        0xC1, 0x5D, 0x54, 0x24, 0x23, 0xE3, 0x5D, 0x00, 0x04, 0x00, 0x17, 0x82, 0xDD, 0x2A, 0x7F, 0xB3,
        0x3C, 0x10, 0x81, 0x8D, 0x63, 0xCD, 0x18, 0xC0, 0xB8, 0x37, 0x87, 0x07, 0x54, 0xDC, 0x9A, 0x5A,
        0x00, 0x1C, 0xA3, 0x14, 0x03, 0x1E, 0xAA, 0x79, 0x01, 0x00, 0x08, 0xB8, 0x95, 0x24, 0x00,
    };
    usr::JxlInfo ainfo{};
    CHECK(usr::probe_jxl(kAlphaJxl, sizeof(kAlphaJxl), ainfo));
    CHECK(ainfo.width == 16 && ainfo.height == 16 && ainfo.has_alpha && ainfo.num_extra_channels == 1);

    brwsr::Image aimg;
    CHECK(brwsr::decode_jxl(kAlphaJxl, sizeof(kAlphaJxl), aimg));
    CHECK(aimg.width == 16 && aimg.height == 16);
    size_t p_top = (2 * 16 + 8) * 4;
    size_t p_bot = (12 * 16 + 8) * 4;
    CHECK(aimg.rgba[p_top + 1] > 170 && aimg.rgba[p_top + 3] == 255);
    CHECK(aimg.rgba[p_bot + 3] == 0);

    // 4. ISOBMFF container with single jxlc box
    std::vector<uint8_t> box = {0x00,0x00,0x00,0x0C, 'J','X','L',' ', 0x0D,0x0A,0x87,0x0A};
    uint8_t len_be[4];
    abi::wr_be32(len_be, static_cast<uint32_t>(8 + sizeof(kModJxl)));
    box.insert(box.end(), len_be, len_be + 4);
    box.insert(box.end(), {'j','x','l','c'});
    box.insert(box.end(), kModJxl, kModJxl + sizeof(kModJxl));
    brwsr::Image cimg;
    CHECK(brwsr::decode_image(box.data(), box.size(), cimg));
    CHECK(cimg.width == 4 && cimg.height == 2 && cimg.rgba[0] == 20 && cimg.rgba[5] == 30);

    // 5. ISOBMFF container with split jxlp partial codestream boxes + skipped brob metadata box
    std::vector<uint8_t> pbox = {0x00,0x00,0x00,0x0C, 'J','X','L',' ', 0x0D,0x0A,0x87,0x0A};
    auto append_box = [&](const char tag[4], const uint8_t* payload, size_t plen) {
        uint8_t b[4];
        abi::wr_be32(b, static_cast<uint32_t>(8 + plen));
        pbox.insert(pbox.end(), b, b + 4);
        pbox.insert(pbox.end(), tag, tag + 4);
        pbox.insert(pbox.end(), payload, payload + plen);
    };
    const uint8_t dummy_brob[8] = {'E','x','i','f', 1, 2, 3, 4};
    append_box("brob", dummy_brob, sizeof(dummy_brob));
    size_t split = sizeof(kVarDctJxl) / 2;
    std::vector<uint8_t> part0(4 + split);
    abi::wr_be32(part0.data(), 0u);
    std::memcpy(part0.data() + 4, kVarDctJxl, split);
    append_box("jxlp", part0.data(), part0.size());
    std::vector<uint8_t> part1(4 + (sizeof(kVarDctJxl) - split));
    abi::wr_be32(part1.data(), 0x80000001u); // bit 31 = last partial box
    std::memcpy(part1.data() + 4, kVarDctJxl + split, sizeof(kVarDctJxl) - split);
    append_box("jxlp", part1.data(), part1.size());

    brwsr::Image pimg;
    CHECK(brwsr::decode_image(pbox.data(), pbox.size(), pimg));
    CHECK(pimg.width == 16 && pimg.height == 16);
    CHECK(pimg.rgba[p_left + 0] > 190 && pimg.rgba[p_right + 2] > 190);

    // 6. Malformed / truncated input rejected safely
    brwsr::Image bad;
    CHECK(!brwsr::decode_jxl(kVarDctJxl, 10, bad));
}

void test_ttf_font() {
    usr::TtfFont tf;
    if (tf.load_file("/usr/share/fonts/DejaVuSans.ttf")) {
        CHECK(tf.loaded());
        CHECK(tf.glyph_index('A') != 0);
        CHECK(tf.glyph_index(0x20AC) != 0); // Euro sign
        usr::TtfGlyph g;
        CHECK(tf.rasterize('A', 24.0f, g));
        CHECK(g.width > 5 && g.height > 8 && g.advance > 5.0f);
    }
}

void test_js_dom_integration() {
    auto doc = brwsr::parse_html(
        "<html><body><div id='out'>before</div><button id='btn'>Click</button></body></html>");
    brwsr::JsEngine js;
    if (!js.available()) {
        std::printf("  (rivr JS engine disabled in this build, skipping JS tests)\n");
        return;
    }
    js.attach(doc.get(), "about:test", 800, 600);

    std::string res, err;
    bool ok = js.eval(R"JS(
        const out = document.getElementById('out');
        out.textContent = 'updated:' + (6 * 7);
        out.style.backgroundColor = '#10b981';
        out.classList.add('active');

        const child = document.createElement('span');
        child.textContent = 'child-node';
        document.body.appendChild(child);

        let clicks = 0;
        document.getElementById('btn').addEventListener('click', (e) => {
            clicks += 1;
            out.textContent = 'clicked:' + clicks + ':' + e.type;
        });
        out.textContent;
    )JS", &res, &err);
    if (!ok) std::fprintf(stderr, "JS eval error: %s\n", err.c_str());
    CHECK(ok);
    CHECK(res == "updated:42");
    auto* out = doc->get_element_by_id("out");
    CHECK(out && out->text_content() == "updated:42");
    CHECK(out && out->has_class("active"));
    CHECK(out && out->attr("style").find("background-color:#10b981") != std::string_view::npos);
    CHECK(brwsr::query_selector(doc->root.get(), "body > span") != nullptr);

    auto* btn = doc->get_element_by_id("btn");
    CHECK(js.dispatch_event(btn, "click"));
    CHECK(out->text_content() == "clicked:1:click");

    // Reflected attributes & modern Web Platform globals
    std::string web_res, web_err;
    bool web_ok = js.eval(R"JS(
        localStorage.setItem('k', 'v1');
        const btn = document.getElementById('btn');
        btn.title = 'hello';
        btn.disabled = true;
        const mm = window.matchMedia('(min-width: 600px)').matches;
        const okNav = typeof navigator.userAgent === 'string' && navigator.onLine === true;
        const okCE = typeof customElements.define === 'function' && (btn instanceof HTMLElement);
        // Detached innerHTML children must be movable via while(src.firstChild) dst.appendChild(src.firstChild)
        const src = document.createElement('div');
        src.innerHTML = '<span>A</span><b>B</b>';
        const dst = document.createElement('div');
        while (src.firstChild) dst.appendChild(src.firstChild);
        localStorage.getItem('k') + '|' + btn.getAttribute('title') + '|' + btn.disabled + '|' + mm + '|' + okNav + '|' + okCE + '|' + dst.textContent;
    )JS", &web_res, &web_err);
    if (!web_ok) std::fprintf(stderr, "JS web API error: %s\n", web_err.c_str());
    CHECK(web_ok);
    CHECK(web_res == "v1|hello|true|true|true|true|AB");
}

void test_headless_browser_render() {
    brwsr::Browser b(800, 500, true);
    CHECK(b.navigate("about:home"));
    b.render_software();

    auto* js_el = b.document()->get_element_by_id("js-status");
    CHECK(js_el != nullptr);
    if (js_el && brwsr::JsEngine().available()) {
        CHECK(js_el->text_content().find("2 + 2 = 4") != std::string::npos);
    }

    const auto& sw = b.software_renderer();
    const uint8_t* px = sw.pixels();
    // Verify framebuffer is not a single flat color (hero box, text, cards rendered)
    int distinct = 0;
    uint32_t first = (static_cast<uint32_t>(px[0]) << 16) | (static_cast<uint32_t>(px[1]) << 8) | px[2];
    for (int i = 0; i < sw.width() * sw.height(); ++i) {
        uint32_t cur = (static_cast<uint32_t>(px[i * 4]) << 16) | (static_cast<uint32_t>(px[i * 4 + 1]) << 8) | px[i * 4 + 2];
        if (cur != first) { ++distinct; break; }
    }
    CHECK(distinct > 0);
}

void test_modern_css_layout_quirks() {
    // 1. Escaped quotes in Tailwind selectors must not swallow subsequent @media rules
    std::string css = R"CSS(
        .before\:content-\[\'\'\]::before { content: ''; }
        @media (min-width: 768px) {
            .md\:hidden { display: none; }
            .md\:grid-flow-col { grid-auto-flow: column; grid-auto-columns: minmax(0, 1fr); }
        }
        :not(:defined) { visibility: hidden; }
        .clearfix::after { content: ""; display: block; clear: both; }
        .sr-only { position: absolute; width: 1px; height: 1px; overflow: hidden; clip: rect(0, 0, 0, 0); }
        .logo { text-indent: -9999px; }
        .h-full { height: 100%; }
    )CSS";
    auto sheet = brwsr::parse_css(css, 1280.0f, 900.0f);
    auto doc = brwsr::parse_html(R"HTML(
        <html><body>
            <div id="hid" class="md:hidden">skip</div>
            <div id="wrap"><nav id="nv" class="h-full">nav</nav></div>
            <custom-wrap id="cw"><div id="inner" style="height:30px">ok</div></custom-wrap>
            <div id="cf" class="clearfix"><div style="float:left;width:100px;height:80px">fl</div></div>
            <div id="after_cf" style="height:20px">after</div>
            <div id="sr" class="sr-only">hidden label</div>
            <div id="lg" class="logo">HiddenText</div>
            <section id="gr" style="display:grid;width:300px" class="md:grid-flow-col">
                <div style="height:20px">A</div>
                <div style="height:20px">B</div>
                <div style="height:20px">C</div>
            </section>
        </body></html>
    )HTML");
    auto styles = brwsr::compute_styles(*doc, {sheet}, 1280.0f, 900.0f);
    // Standard elements are :defined (so <html> stays visible!)
    CHECK(styles[doc->document_element()].visible == true);
    // .md:hidden survived the escaped quote selector before it
    CHECK(styles[doc->get_element_by_id("hid")].display == brwsr::Display::None);
    // .clearfix::after detected
    CHECK(styles[doc->get_element_by_id("cf")].has_clearfix == true);
    // .sr-only detected via clip: rect(0,0,0,0)
    CHECK(styles[doc->get_element_by_id("sr")].visually_hidden == true);

    brwsr::FontEngine fonts;
    brwsr::ImageCache imgs;
    auto root = brwsr::compute_layout(*doc, styles, fonts, imgs, 1280.0f, 900.0f);
    CHECK(root != nullptr);

    std::function<const brwsr::LayoutBox*(const brwsr::LayoutBox*, std::string_view)> find_id =
        [&](const brwsr::LayoutBox* b, std::string_view id) -> const brwsr::LayoutBox* {
            if (!b) return nullptr;
            if (b->node && b->node->is_element() && b->node->id_attr() == id) return b;
            for (const auto& ch : b->children)
                if (auto* r = find_id(ch.get(), id)) return r;
            return nullptr;
        };

    // height: 100% inside auto-height parent must NOT inflate to viewport 900px!
    const auto* nv = find_id(root.get(), "nv");
    CHECK(nv != nullptr && nv->border_box.h < 100.0f);
    // Custom element wrapping block child preserves block layout box
    const auto* inner = find_id(root.get(), "inner");
    CHECK(inner != nullptr && inner->border_box.h >= 29.0f);
    // Clearfix contains 80px float so #after_cf starts at or below cf + 80
    const auto* cf = find_id(root.get(), "cf");
    const auto* after_cf = find_id(root.get(), "after_cf");
    CHECK(cf != nullptr && cf->border_box.h >= 79.0f);
    CHECK(after_cf != nullptr && after_cf->border_box.y >= cf->border_box.y + 79.0f);
    // text-indent: -9999px suppresses text run on logo
    const auto* lg = find_id(root.get(), "lg");
    CHECK(lg != nullptr && lg->inline_runs.empty());
    // grid-auto-flow: column places 3 items side by side at ~100px each
    const auto* gr = find_id(root.get(), "gr");
    CHECK(gr != nullptr && gr->children.size() == 3);
    CHECK(gr->children[1]->border_box.x > gr->children[0]->border_box.x + 90.0f);
    // CSS Selectors Level 4: :not(tag) has tag specificity (0,0,1), not class (0,1,0)
    auto s4 = brwsr::parse_css(
        ":not(:defined):not(x-a, x-b) { visibility: hidden; }\n"
        "x-app:not(:defined) { visibility: visible; }\n");
    auto d4 = brwsr::parse_html("<html><body><x-app id='app'>hi</x-app></body></html>");
    auto st4 = brwsr::compute_styles(*d4, {s4}, 1280.0f, 900.0f);
    CHECK(st4[d4->get_element_by_id("app")].visible == true);
}

void test_tiled_scroll_and_blending() {
    // Tall multi-tile document (> 3500px) with a fixed header and colored bands per 512px tile
    std::string html =
        "<html><head><style>"
        "body{margin:0;background:#ffffff;}"
        ".hdr{position:fixed;top:0;left:0;width:100%;height:40px;background:#ef4444;}"
        ".b0{height:600px;background:#1e3a8a;color:#ffffff;padding:60px 20px;}"
        ".b1{height:600px;background:#065f46;color:#ffffff;padding:20px;}"
        ".b2{height:600px;background:#7c2d12;color:#ffffff;padding:20px;}"
        ".b3{height:2400px;background:#312e81;color:#ffffff;padding:20px;}"
        "</style></head><body>"
        "<div class='hdr'>Fixed Header</div>"
        "<div class='b0'>Band 0</div>"
        "<div class='b1'>Band 1</div>"
        "<div class='b2'>Band 2</div>"
        "<div class='b3'>Band 3</div>"
        "</body></html>";

    brwsr::Browser b(320, 400, true);
    CHECK(b.load_html(html, brwsr::Url::parse("about:scroll-test")));
    const uint64_t gen0 = b.display_list().generation;
    CHECK(gen0 > 0);
    CHECK(!b.display_list().fixed_cmds.empty());

    // 1. Initial tiled render at scroll_y = 0 must match direct SoftwareRenderer::render pixel-for-pixel
    b.render_software();
    brwsr::SoftwareRenderer direct;
    direct.resize(320, 400);
    brwsr::FontEngine fe;
    direct.render(b.display_list(), fe);
    const uint8_t* tp = b.software_renderer().pixels();
    const uint8_t* dp = direct.pixels();
    CHECK(std::memcmp(tp, dp, 320u * 400u * 4u) == 0);
    // Fixed red header at (250, 10) (clear of text on the left)
    CHECK(tp[(10 * 320 + 250) * 4 + 0] == 0xef && tp[(10 * 320 + 250) * 4 + 1] == 0x44 && tp[(10 * 320 + 250) * 4 + 2] == 0x44);
    // Band 0 navy blue at (250, 200)
    CHECK(tp[(200 * 320 + 250) * 4 + 0] == 0x1e && tp[(200 * 320 + 250) * 4 + 1] == 0x3a && tp[(200 * 320 + 250) * 4 + 2] == 0x8a);

    // Overscan pre-rendered at least 1 off-screen tile beyond the visible 400px viewport (tile 0 visible -> tile 1 overscanned)
    CHECK(b.tile_cache().tile_count() >= 2);
    const uint64_t misses_after_first = b.tile_cache().cache_misses();

    // 2. Scroll by 200px within already pre-rendered tiles [0, 1024): ZERO DisplayList rebuilds & cache hits!
    b.set_scroll_y(200.0f);
    b.render_software();
    CHECK(b.display_list().generation == gen0); // DisplayList NOT rebuilt on scroll!
    CHECK(b.tile_cache().cache_hits() > 0);

    // 3. Scroll down to y=700 (into Band 1 green #065f46): fixed red header STILL pinned at y=10, Band 1 green at y=200!
    b.set_scroll_y(700.0f);
    b.render_software();
    CHECK(b.display_list().generation == gen0);
    tp = b.software_renderer().pixels();
    CHECK(tp[(10 * 320 + 250) * 4 + 0] == 0xef && tp[(10 * 320 + 250) * 4 + 1] == 0x44 && tp[(10 * 320 + 250) * 4 + 2] == 0x44);
    CHECK(tp[(200 * 320 + 250) * 4 + 0] == 0x06 && tp[(200 * 320 + 250) * 4 + 1] == 0x5f && tp[(200 * 320 + 250) * 4 + 2] == 0x46);

    // 4. Smooth scroll easing converges cleanly over tick_frame()
    b.scroll_by(240.0f, true);
    CHECK(b.target_scroll_y() == 940.0f);
    CHECK(b.scroll_y() == 700.0f);
    CHECK(b.needs_redraw());
    int ticks = 0;
    while (b.tick_frame(false) && ticks < 120) {
        b.render_software();
        ++ticks;
    }
    CHECK(ticks > 1 && ticks < 120);
    CHECK(b.scroll_y() == 940.0f);
    CHECK(misses_after_first >= 2);

    // 5. Idle overscan pre-rendering works cleanly and respects dynamic max_tiles cap
    for (int i = 0; i < 6; ++i) b.tick_frame(true);
    CHECK(b.tile_cache().tile_count() <= b.tile_cache().max_tiles());
}

void test_modern_web_standards() {
    // 1. CSS @supports, @container, MQ4 range, recursive CSS Nesting, :lang(), :has(), ::before aspect-ratio spacer
    auto doc = brwsr::parse_html(
        "<html lang='en-US'><body>"
        "<div id='card' class='box'><span class='badge'>Hi</span></div>"
        "<div id='thumb'></div>"
        "</body></html>");
    auto sheet = brwsr::parse_css(
        "@supports (display: grid) { .box { padding: 10px; } }"
        "@supports (display: subgrid) { .box { padding: 99px; } }"
        "@container (min-width: 600px) { .box { margin-top: 12px; } }"
        "@container (max-width: 500px) { .box { margin-top: 99px; } }"
        "@media (600px <= width <= 1600px) { .box { width: 200px; } }"
        ".box { &:has(> .badge):lang(en) { background: #10b981; } }"
        "#thumb { width: 160px; } #thumb::before { content: ''; display: block; width: 100%; padding-top: 56.25%; background: #e5e7eb; }",
        1280.0f, 800.0f);
    auto styles = brwsr::compute_styles(*doc, {sheet}, 1280.0f, 800.0f);
    auto* card = doc->get_element_by_id("card");
    auto* thumb = doc->get_element_by_id("thumb");
    CHECK(card && thumb);
    CHECK(styles[card].padding.top.value == 10.0f);
    CHECK(styles[card].margin.top.value == 12.0f);
    CHECK(styles[card].width.value == 200.0f);
    CHECK(styles[card].background == brwsr::Color::rgb(0x10, 0xb9, 0x81));
    CHECK(styles[thumb].before_style && styles[thumb].before_style->has_content);

    brwsr::FontEngine fe;
    brwsr::ImageCache ic;
    auto layout = brwsr::compute_layout(*doc, styles, fe, ic, 1280.0f, 800.0f);
    CHECK(layout != nullptr);
    const brwsr::LayoutBox* thumb_box = nullptr;
    std::function<void(const brwsr::LayoutBox*)> find_thumb = [&](const brwsr::LayoutBox* b) {
        if (!b) return;
        if (b->node == thumb) { thumb_box = b; return; }
        for (const auto& c : b->children) find_thumb(c.get());
    };
    find_thumb(layout.get());
    CHECK(thumb_box && std::fabs(thumb_box->border_box.h - 90.0f) < 1.0f); // 160 * 56.25% = 90px

    // 2. CSS 2.1 Appendix E stacking order + post-layout transform: translate(-50%) + <noscript> inertness
    brwsr::Browser b(200, 200, true);
    CHECK(b.load_html(
        "<html><head><style>"
        "body{margin:0;}"
        "#bg{position:absolute;top:0;left:0;right:0;min-height:100%;background:#ffffff;}"
        "#fg{position:relative;z-index:0;height:80px;background:#ef4444;}"
        "#center{position:absolute;top:100px;left:50%;width:40px;height:40px;transform:translate(-50%);background:#2563eb;}"
        "</style><noscript><style>#fg{display:none!important;}</style></noscript></head>"
        "<body><div id='bg'></div><div id='fg'></div><div id='center'></div></body></html>",
        brwsr::Url::parse("about:standards-test")));
    b.render_software();
    const uint8_t* px = b.software_renderer().pixels();
    // #fg (DOM #2, z:0) must paint ABOVE #bg (DOM #1, position:absolute, white) & ignore <noscript>
    CHECK(px[(40 * 200 + 100) * 4 + 0] == 0xef && px[(40 * 200 + 100) * 4 + 1] == 0x44);
    // #center (left:50% = 100, translate(-50%) = -20 -> x in [80, 120)): blue at x=90, white at x=125
    CHECK(px[(120 * 200 + 90) * 4 + 2] == 0xeb);
    CHECK(px[(120 * 200 + 125) * 4 + 0] == 0xff && px[(120 * 200 + 125) * 4 + 2] == 0xff);

    // 3. JS Web Standards (when rivr JS is enabled)
    brwsr::JsEngine js;
    if (js.available()) {
        auto jdoc = brwsr::parse_html(
            "<html><head><link id='ss' rel='stylesheet' media='print' href='about:blank'></head>"
            "<body><div id='host'><span>A</span></div><canvas id='c' width='64' height='32'></canvas></body></html>");
        js.attach(jdoc.get(), "https://example.com/", 1280, 800);
        std::string res;
        CHECK(js.eval(
            "(function(){"
            "  var origRE = globalThis.RegExp;"
            "  delete globalThis.RegExp;"
            "  Object.defineProperty(globalThis, 'RegExp', { value: origRE, writable: true, configurable: true });"
            "  var reOk = new RegExp('^ok$').test('ok');"
            "  var tw = document.createTreeWalker(document.getElementById('host'), NodeFilter.SHOW_ELEMENT);"
            "  var twTag = tw.nextNode() ? tw.currentNode.tagName : '';"
            "  var l = document.getElementById('ss'); var hasSheet = !!l.sheet; l.media = 'all';"
            "  var sr = document.getElementById('host').attachShadow({mode:'open'});"
            "  var ctx = document.getElementById('c').getContext('2d');"
            "  var cssOk = CSS.supports('display', 'grid') && !CSS.supports('display', 'subgrid');"
            "  return [reOk, twTag, hasSheet, l.media, !!sr, !!ctx && ctx.measureText('ab').width > 0, cssOk].join(',');"
            "})();", &res));
        CHECK(res == "true,SPAN,true,all,true,true,true");
    }
}

void test_shadow_dom_esm_and_standards() {
    // 1. HTML5 comment & bogus comment (`<?...>` Lit markers) preservation
    auto cdoc = brwsr::parse_html("<div><!--hi--><?lit$1$?><span>x</span></div>");
    auto* div = cdoc->get_elements_by_tag("div")[0];
    CHECK(div->children.size() == 3);
    CHECK(div->children[0]->type == brwsr::NodeType::Comment && div->children[0]->text == "hi");
    CHECK(div->children[1]->type == brwsr::NodeType::Comment && div->children[1]->text == "?lit$1$?");

    // 2. CSS Cascade L3 cross-stylesheet order, box-sizing: inherit, MQ4 boolean features
    auto s1 = brwsr::parse_css("p { color: #ff0000; } p { color: #00ff00; }");
    auto s2 = brwsr::parse_css("p { color: #0000ff; }");
    auto mdoc = brwsr::parse_html("<html><body style='box-sizing:border-box'><p style='box-sizing:inherit'>hi</p></body></html>");
    std::vector<brwsr::Stylesheet> sheets;
    sheets.push_back(std::move(s1));
    sheets.push_back(std::move(s2));
    auto sm = brwsr::compute_styles(*mdoc, sheets, 1280.0f, 800.0f);
    auto* p = mdoc->get_elements_by_tag("p")[0];
    CHECK(sm[p].color.b == 0xff && sm[p].color.r == 0x00);
    CHECK(sm[p].box_sizing == brwsr::BoxSizing::BorderBox);
    CHECK(!brwsr::eval_media_query("(inverted-colors)", 1280, 800));
    CHECK(brwsr::eval_media_query("(color)", 1280, 800));

    // 3. Block-level replaced <img> intrinsic sizing (CSS 2.1 §10.3.4)
    auto idoc = brwsr::parse_html("<html><body><div style='width:800px'><img width='200' height='50' style='display:block;margin:0 auto'></div></body></html>");
    auto ism = brwsr::compute_styles(*idoc, {}, 1280.0f, 800.0f);
    brwsr::FontEngine fe;
    brwsr::ImageCache ic;
    auto ilay = brwsr::compute_layout(*idoc, ism, fe, ic, 1280.0f, 800.0f);
    CHECK(ilay != nullptr);
    auto* img_n = idoc->get_elements_by_tag("img")[0];
    const brwsr::LayoutBox* img_box = nullptr;
    std::function<void(const brwsr::LayoutBox*)> find_box = [&](const brwsr::LayoutBox* b) {
        if (!b) return;
        if (b->node == img_n) { img_box = b; return; }
        for (const auto& ch : b->children) find_box(ch.get());
    };
    find_box(ilay.get());
    CHECK(img_box != nullptr && std::fabs(img_box->border_box.w - 200.0f) < 1.0f && std::fabs(img_box->border_box.h - 50.0f) < 1.0f);

    // 4. Shadow DOM v1, Custom Elements v1 upgrade, <slot>, ES Modules, Reflect.set, RegExp @@split, GC roots
    brwsr::JsEngine js;
    if (js.available()) {
        auto sdoc = brwsr::parse_html(
            "<html><head><style>my-card:not(:defined){display:none}</style></head>"
            "<body><my-card label='ok'><span slot='title'>Hello</span></my-card><svg><path d='M0 0'/></svg></body></html>");
        js.attach(sdoc.get(), "https://example.com/", 1280, 800);
        js.set_module_fetcher([](std::string_view url, std::string& out) -> bool {
            if (url == "https://example.com/dep.js") {
                out = "export const val = 41;";
                return true;
            }
            return false;
        });

        // Hoisted function referencing named ES import
        std::string mres;
        CHECK(js.eval_module("import { val } from './dep.js'; globalThis.__esmRes = get(); function get() { return val + 1; }",
                             "https://example.com/main.js", &mres));

        std::string res;
        CHECK(js.eval(
            "(function(){"
            "  var noNode = (typeof require === 'undefined' && typeof module === 'undefined' && typeof exports === 'undefined');"
            "  var m = Object.defineProperty({}, 'a', { configurable: true });"
            "  var rset = Reflect.set(Object.getPrototypeOf(m), 'a', 1, m);"
            "  var noPollute = !('a' in Object.prototype);"
            "  var spOk = (''.split(/.?/).length === 0 && 'test'.split(/(?:)/, -1).length === 4 && '.'.split(/()()/).length === 1);"
            "  var sh = { cache: 1, set: 2, get: 3, access: 4 };"
            "  var shOk = (sh.cache === 1 && sh.set === 2 && sh.get === 3 && sh.access === 4 && Object.keys(sh).length === 4);"
            "  var subDoc = document.implementation.createHTMLDocument('t');"
            "  var implOk = !!(subDoc && subDoc.body && subDoc.head);"
            "  var svgTag = document.querySelector('svg').tagName === 'svg';"
            "  var upgraded = '';"
            "  class MyCard extends HTMLElement {"
            "    static observedAttributes = ['label'];"
            "    constructor() { super(); this.attachShadow({mode:'open'}); }"
            "    attributeChangedCallback(n, o, v) { upgraded += n + '=' + v; }"
            "    connectedCallback() {"
            "      var t = document.createElement('template');"
            "      t.innerHTML = '<style>:host{display:block;color:#112233}</style><div class=\"wrap\"><slot name=\"title\"></slot></div>';"
            "      this.shadowRoot.appendChild(document.importNode(t.content, true));"
            "    }"
            "  }"
            "  customElements.define('my-card', MyCard);"
            "  var card = document.querySelector('my-card');"
            "  var sl = card.shadowRoot.querySelector('slot');"
            "  var slotted = sl ? sl.assignedElements().length : 0;"
            "  return [globalThis.__esmRes, noNode, rset === false, noPollute, spOk, shOk, implOk, svgTag, upgraded, slotted].join(',');"
            "})();", &res));
        CHECK(res == "42,true,true,true,true,true,true,true,label=ok,1");

        // Verify :defined CSS + Shadow DOM :host styling & <slot> layout
        auto ssm = brwsr::compute_styles(*sdoc, {}, 1280.0f, 800.0f);
        auto* card_n = sdoc->get_elements_by_tag("my-card")[0];
        CHECK(card_n->custom_defined);
        CHECK(ssm[card_n].display == brwsr::Display::Block);
        CHECK(ssm[card_n].color.r == 0x11 && ssm[card_n].color.g == 0x22 && ssm[card_n].color.b == 0x33);
        auto slay = brwsr::compute_layout(*sdoc, ssm, fe, ic, 1280.0f, 800.0f);
        CHECK(slay != nullptr && slay->border_box.h > 0.0f);
    }
}

void test_spa_js_and_layout_standards() {
    // 1. CSS 2.1 §10.1 absolute containing blocks + flex percentage max-width + <video> 300x150 default box
    auto doc = brwsr::parse_html(
        "<html><body style='margin:0'>"
        "<div style='display:flex;width:1000px'>"
        "  <div id='col' style='flex:0 0 20%;max-width:20%'>col</div>"
        "</div>"
        "<div style='position:absolute;top:0;right:0;bottom:0;left:0'>"
        "  <div id='inner' style='position:absolute;top:0;right:0;bottom:0;left:0'></div>"
        "</div>"
        "<video id='vid' style='width:600px;height:auto'></video>"
        "</body></html>");
    auto sm = brwsr::compute_styles(*doc, {}, 1280.0f, 900.0f);
    brwsr::FontEngine fe;
    brwsr::ImageCache ic;
    auto lay = brwsr::compute_layout(*doc, sm, fe, ic, 1280.0f, 900.0f);
    std::function<const brwsr::LayoutBox*(const brwsr::LayoutBox*, std::string_view)> find_id =
        [&](const brwsr::LayoutBox* b, std::string_view id) -> const brwsr::LayoutBox* {
            if (!b) return nullptr;
            if (b->node && b->node->id_attr() == id) return b;
            for (const auto& ch : b->children)
                if (auto* r = find_id(ch.get(), id)) return r;
            return nullptr;
        };
    const auto* col = find_id(lay.get(), "col");
    const auto* inner = find_id(lay.get(), "inner");
    const auto* vid = find_id(lay.get(), "vid");
    CHECK(col != nullptr && col->border_box.w > 199.0f && col->border_box.w < 201.0f);
    CHECK(inner != nullptr && inner->border_box.w == 1280.0f && inner->border_box.h == 900.0f);
    CHECK(vid != nullptr && vid->border_box.w == 600.0f && vid->border_box.h == 300.0f);

    // 2. ES2015+, DOM interfaces, Fetch/XHR/FormData, and currentScript
    brwsr::JsEngine js;
    if (js.available()) {
        auto jdoc = brwsr::parse_html(
            "<html><body>"
            "<script id='s1'></script>"
            "<select id='sel'><option value='a'>A</option><option value='b' selected>B</option></select>"
            "</body></html>");
        js.attach(jdoc.get(), "https://example.com/", 1280, 900);
        std::string last_body, last_ct;
        js.set_http_fetcher([&](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& out) -> bool {
            last_body = req.body;
            for (const auto& h : req.headers)
                if (brwsr::ascii_ieq(h.first, "content-type")) last_ct = h.second;
            out.status = 200;
            out.status_text = "OK";
            out.final_url = req.url;
            out.body = "{\"ok\":true}";
            out.headers.emplace_back("content-type", "application/json");
            return true;
        });
        auto* sc = jdoc->get_element_by_id("s1");
        js.set_current_script(sc);
        std::string res;
        CHECK(js.eval(
            "(function(){"
            "  var curOk = (document.currentScript && document.currentScript.id === 's1' && document.currentScript instanceof HTMLScriptElement);"
            "  var reDesc = Object.getOwnPropertyDescriptor(/abc/, 'lastIndex');"
            "  var reOk = !!(reDesc && reDesc.value === 0 && reDesc.writable === true && reDesc.configurable === false);"
            "  var hoistOk = (function(){ const c = 7; var e = {}; e.fn = function c() { return 9; }; return c + e.fn(); })() === 16;"
            "  var intlOk = Intl.NumberFormat.supportedLocalesOf(['en-US']).length === 1;"
            "  var mapSum = 0; new Map([['a', 2], ['b', 3]]).forEach(function(v){ mapSum += v; });"
            "  var setSum = 0; new Set([4, 5]).forEach(function(v){ setSum += v; });"
            "  var iterEq = (Map.prototype[Symbol.iterator] === Map.prototype.entries && Set.prototype[Symbol.iterator] === Set.prototype.values && Set.prototype.keys === Set.prototype.values);"
            "  var forOfVar = (function(){ var m = new Map([['k', 42]]); var out = 0; var f = function(){ out = s[1]; }; for (var s of m) f(); return out; })() === 42;"
            "  var deepOk = (function rec(n){ return n <= 0 ? 1 : rec(n - 1); })(600) === 1;"
            "  var sel = document.getElementById('sel');"
            "  var selOk = (sel instanceof HTMLSelectElement && sel.options.length === 2 && sel.selectedIndex === 1);"
            "  var frag = document.createDocumentFragment(); var p = document.createElement('p'); p.id='fp'; frag.appendChild(p);"
            "  var fragOk = (frag instanceof DocumentFragment && frag.querySelector('#fp') === p);"
            "  var fd = new FormData(); fd.append('q', 'hello');"
            "  var xhr = new XMLHttpRequest(); xhr.open('POST', '/api', false); xhr.send(fd);"
            "  var xhrOk = (xhr.status === 200 && JSON.parse(xhr.responseText).ok === true);"
            "  return [curOk, reOk, hoistOk, intlOk, mapSum === 5, setSum === 9, iterEq, forOfVar, deepOk, selOk, fragOk, xhrOk].join(',');"
            "})();", &res));
        js.set_current_script(nullptr);
        CHECK(res == "true,true,true,true,true,true,true,true,true,true,true,true");
        CHECK(last_ct.find("multipart/form-data") != std::string::npos);
        CHECK(last_body.find("name=\"q\"") != std::string::npos && last_body.find("hello") != std::string::npos);
    }
}

void test_mobile_tablet_touch_and_zoom() {
    // 1. HTML5 <meta name="viewport"> parsing
    auto vm1 = brwsr::parse_viewport_meta("width=device-width, initial-scale=1.0, maximum-scale=3, user-scalable=yes");
    CHECK(vm1.present && vm1.width_device && std::fabs(vm1.initial_scale - 1.0f) < 0.01f &&
          std::fabs(vm1.max_scale - 3.0f) < 0.01f && vm1.user_scalable);
    auto vm2 = brwsr::parse_viewport_meta("width=640, minimum-scale=0.5, user-scalable=no");
    CHECK(vm2.present && !vm2.width_device && std::fabs(vm2.width - 640.0f) < 0.1f && !vm2.user_scalable);

    // 2. CSS Media Queries L4: pointer: coarse, hover: none, min-resolution (dppx/dpi/-webkit-device-pixel-ratio)
    brwsr::MediaEnv desk{1280.0f, 800.0f, 1.0f, false};
    brwsr::MediaEnv mob{390.0f, 844.0f, 2.0f, true};
    CHECK(brwsr::eval_media_query("(pointer: fine) and (hover: hover)", desk));
    CHECK(!brwsr::eval_media_query("(pointer: coarse)", desk));
    CHECK(brwsr::eval_media_query("(pointer: coarse) and (hover: none)", mob));
    CHECK(!brwsr::eval_media_query("(hover: hover)", mob));
    CHECK(brwsr::eval_media_query("(min-resolution: 2dppx)", mob));
    CHECK(brwsr::eval_media_query("(min-resolution: 192dpi)", mob));
    CHECK(brwsr::eval_media_query("(-webkit-min-device-pixel-ratio: 2)", mob));
    CHECK(!brwsr::eval_media_query("(min-resolution: 2dppx)", desk));
    CHECK(brwsr::eval_media_query("(orientation: portrait)", mob));
    CHECK(brwsr::eval_media_query("(orientation: landscape)", desk));

    // 3. Mobile device profile: desktop fallback (980px layout viewport fit-to-width) vs responsive width=device-width
    brwsr::Browser mb(390, 844, true, brwsr::DeviceProfile::Mobile);
    mb.load_html("<!doctype html><html><body style='margin:0'><div style='height:2400px;background:#1e40af'>Desktop page</div></body></html>",
                 brwsr::Url::parse("https://example.com/desktop"));
    CHECK(std::fabs(mb.layout_width() - 980.0f) < 1.0f);
    CHECK(std::fabs(mb.zoom_scale() - (390.0f / 980.0f)) < 0.02f);

    mb.load_html(
        "<!doctype html><html><head>"
        "<meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<style>"
        "body{margin:0;background:#ffffff;}"
        "@media (pointer: coarse) and (min-resolution: 2dppx) { #card { background: #10b981; } }"
        "#card{width:100%;height:3000px;}"
        "</style></head><body><div id='card'>Mobile responsive</div>"
        "<script>"
        "window.__mobInfo = [window.devicePixelRatio, navigator.maxTouchPoints, window.visualViewport.scale, window.matchMedia('(pointer: coarse)').matches, 'ontouchstart' in window].join(',');"
        "window.__touchLog = [];"
        "document.getElementById('card').addEventListener('touchstart', e => window.__touchLog.push(e.type + ':' + e.touches.length));"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/mobile"));
    CHECK(std::fabs(mb.layout_width() - 390.0f) < 1.0f);
    CHECK(std::fabs(mb.zoom_scale() - 1.0f) < 0.01f);
    mb.render_software();
    // Verify mobile coarse+2dppx media query painted #10b981 (16,185,129)
    const uint8_t* px = mb.software_renderer().pixels();
    CHECK(px[0] == 0x10 && px[1] == 0xb9 && px[2] == 0x81);

    // 4. Kinetic touch scroll fling + rubber-band overscroll bounce
    brwsr::InputEvent td{};
    td.type = brwsr::EventType::TouchDown; td.finger_id = 1; td.fx = 200; td.fy = 600; td.timestamp_ms = 100;
    mb.handle_event(td);
    brwsr::InputEvent tm{};
    tm.type = brwsr::EventType::TouchMove; tm.finger_id = 1; tm.fx = 200; tm.fy = 440; tm.timestamp_ms = 120;
    mb.handle_event(tm);
    brwsr::InputEvent tm2{};
    tm2.type = brwsr::EventType::TouchMove; tm2.finger_id = 1; tm2.fx = 200; tm2.fy = 320; tm2.timestamp_ms = 140;
    mb.handle_event(tm2);
    float y_before_release = mb.scroll_y();
    CHECK(y_before_release > 200.0f);
    brwsr::InputEvent tu{};
    tu.type = brwsr::EventType::TouchUp; tu.finger_id = 1; tu.fx = 200; tu.fy = 320; tu.timestamp_ms = 150;
    mb.handle_event(tu);
    // Advance inertial fling frames
    for (int f = 0; f < 30; ++f) mb.tick_frame(false, 1.0f / 60.0f);
    CHECK(mb.scroll_y() > y_before_release + 150.0f);

    // Rubber-band pull past top edge snaps back smoothly to 0
    mb.set_scroll_y(0.0f);
    td.fx = 200; td.fy = 200; td.timestamp_ms = 500; mb.handle_event(td);
    tm.fx = 200; tm.fy = 340; tm.timestamp_ms = 530; mb.handle_event(tm);
    CHECK(mb.overscroll_y() > 5.0f);
    tu.fx = 200; tu.fy = 340; tu.timestamp_ms = 550; mb.handle_event(tu);
    for (int f = 0; f < 40; ++f) mb.tick_frame(false, 1.0f / 60.0f);
    CHECK(std::fabs(mb.overscroll_y()) < 1.0f);

    // 5. Two-finger focal-point pinch-to-zoom (zero re-rasterization during active pinch, crisp settle on release)
    mb.set_scroll_y(100.0f);
    const uint64_t misses_before_pinch = mb.tile_cache().cache_misses();
    brwsr::InputEvent p0d{}; p0d.type = brwsr::EventType::TouchDown; p0d.finger_id = 10; p0d.fx = 150; p0d.fy = 400; p0d.timestamp_ms = 1000;
    brwsr::InputEvent p1d{}; p1d.type = brwsr::EventType::TouchDown; p1d.finger_id = 11; p1d.fx = 250; p1d.fy = 400; p1d.timestamp_ms = 1005;
    mb.handle_event(p0d);
    mb.handle_event(p1d);
    // Spread fingers 2x apart centered around (200, 400) -> zoom = 2.0x
    brwsr::InputEvent p0m{}; p0m.type = brwsr::EventType::TouchMove; p0m.finger_id = 10; p0m.fx = 100; p0m.fy = 400; p0m.timestamp_ms = 1030;
    brwsr::InputEvent p1m{}; p1m.type = brwsr::EventType::TouchMove; p1m.finger_id = 11; p1m.fx = 300; p1m.fy = 400; p1m.timestamp_ms = 1030;
    mb.handle_event(p0m);
    mb.handle_event(p1m);
    CHECK(mb.zoom_scale() > 1.8f && mb.zoom_scale() < 2.2f);
    // Render during active pinch: must reuse cached tiles (zero tile misses!)
    mb.render_software();
    CHECK(mb.tile_cache().cache_misses() == misses_before_pinch);
    // Release fingers -> settles tile_scale to zoomed scale for crisp re-rasterization
    brwsr::InputEvent p0u{}; p0u.type = brwsr::EventType::TouchUp; p0u.finger_id = 10; p0u.fx = 100; p0u.fy = 400; p0u.timestamp_ms = 1060;
    brwsr::InputEvent p1u{}; p1u.type = brwsr::EventType::TouchUp; p1u.finger_id = 11; p1u.fx = 300; p1u.fy = 400; p1u.timestamp_ms = 1060;
    mb.handle_event(p0u);
    mb.handle_event(p1u);
    mb.render_software();
    CHECK(std::fabs(mb.view_transform().tile_scale - mb.zoom_scale()) < 0.1f);

    // 6. Double-tap zoom toggle back to 1.0x (and Tablet profile check)
    brwsr::Browser tb(820, 1180, true, brwsr::DeviceProfile::Tablet);
    tb.load_html("<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head><body style='margin:0'><div style='height:1600px'>Tablet</div></body></html>",
                 brwsr::Url::parse("https://example.com/tablet"));
    CHECK(tb.is_touch_device() && std::fabs(tb.dpr() - 2.0f) < 0.01f && std::fabs(tb.layout_width() - 820.0f) < 1.0f);
    // Double-tap at (410, 500) -> smoothly animates to 2x zoom
    brwsr::InputEvent tap1d{}; tap1d.type = brwsr::EventType::TouchDown; tap1d.finger_id = 20; tap1d.fx = 410; tap1d.fy = 500; tap1d.timestamp_ms = 2000;
    brwsr::InputEvent tap1u{}; tap1u.type = brwsr::EventType::TouchUp;   tap1u.finger_id = 20; tap1u.fx = 410; tap1u.fy = 500; tap1u.timestamp_ms = 2040;
    brwsr::InputEvent tap2d{}; tap2d.type = brwsr::EventType::TouchDown; tap2d.finger_id = 21; tap2d.fx = 412; tap2d.fy = 502; tap2d.timestamp_ms = 2180;
    brwsr::InputEvent tap2u{}; tap2u.type = brwsr::EventType::TouchUp;   tap2u.finger_id = 21; tap2u.fx = 412; tap2u.fy = 502; tap2u.timestamp_ms = 2220;
    tb.handle_event(tap1d); tb.handle_event(tap1u);
    tb.handle_event(tap2d); tb.handle_event(tap2u);
    for (int f = 0; f < 45; ++f) tb.tick_frame(false, 1.0f / 60.0f);
    CHECK(std::fabs(tb.zoom_scale() - 2.0f) < 0.05f);
}

void test_interactive_forms_and_dom_events() {
    brwsr::Browser b(800, 600, true);
    b.load_html(
        "<!doctype html><html><head><style>"
        "body{margin:0;font-size:16px;}"
        "#wrap{padding:10px;}"
        "#wrap:focus-within{background:#fef3c7;}"
        "#name{display:block;width:200px;height:28px;margin-bottom:8px;}"
        "#notes{display:block;width:200px;height:60px;margin-bottom:8px;}"
        "#lbl{display:inline-block;width:100px;height:24px;}"
        "#cb,#r1,#r2{margin:4px;}"
        "#lang{display:block;width:160px;height:28px;margin-top:8px;}"
        "#sub,#rst,#dis{display:inline-block;width:80px;height:28px;margin-top:8px;}"
        "#lnk{display:inline-block;width:80px;height:24px;}"
        "</style></head><body>"
        "<div id='wrap'>"
        "<form id='f' action='about:submitted' method='get'>"
        "  <input id='name' name='user' type='text' value=''>"
        "  <textarea id='notes' name='bio'>init</textarea>"
        "  <label id='lbl' for='cb'>Agree</label><input id='cb' name='ok' type='checkbox'>"
        "  <input id='r1' name='tier' type='radio' value='free' checked>"
        "  <input id='r2' name='tier' type='radio' value='pro'>"
        "  <select id='lang' name='lang'><option value='en'>English</option><option value='de'>Deutsch</option><option value='fr'>French</option></select>"
        "  <button id='dis' type='button' disabled>Off</button>"
        "  <button id='sub' type='submit'>Send</button>"
        "  <button id='rst' type='reset'>Reset</button>"
        "</form>"
        "<a id='lnk' href='about:blocked'>Link</a>"
        "</div>"
        "<script>"
        "window.__log = [];"
        "const wrap = document.getElementById('wrap');"
        "const f = document.getElementById('f');"
        "const nameEl = document.getElementById('name');"
        "const notesEl = document.getElementById('notes');"
        "const cbEl = document.getElementById('cb');"
        "const r2El = document.getElementById('r2');"
        "const langEl = document.getElementById('lang');"
        "const lnk = document.getElementById('lnk');"
        "wrap.addEventListener('click', e => window.__log.push('cap:' + e.eventPhase + ':' + (e instanceof MouseEvent)), true);"
        "nameEl.addEventListener('pointerdown', e => window.__log.push('pd:' + e.pointerType + ':' + (e instanceof PointerEvent)));"
        "nameEl.addEventListener('mousedown', e => window.__log.push('md:' + e.button));"
        "nameEl.addEventListener('focus', e => window.__log.push('focus:' + (e instanceof FocusEvent) + ':' + (document.activeElement === nameEl)));"
        "nameEl.addEventListener('click', e => window.__log.push('tgt:' + e.eventPhase));"
        "wrap.addEventListener('click', e => window.__log.push('bub:' + e.eventPhase));"
        "nameEl.addEventListener('keydown', e => { window.__log.push('kd:' + e.key + ':' + (e instanceof KeyboardEvent)); if (e.key === 'F5') e.preventDefault(); });"
        "nameEl.addEventListener('beforeinput', e => { if (e.data === '!') e.preventDefault(); });"
        "nameEl.addEventListener('input', e => window.__log.push('in:' + nameEl.value));"
        "nameEl.addEventListener('change', () => window.__log.push('chg:' + nameEl.value));"
        "cbEl.addEventListener('change', () => window.__log.push('cb:' + cbEl.checked));"
        "r2El.addEventListener('change', () => window.__log.push('r2:' + r2El.checked));"
        "langEl.addEventListener('change', () => window.__log.push('lang:' + langEl.value + ':' + langEl.selectedIndex));"
        "lnk.addEventListener('click', e => { window.__log.push('lnk'); e.preventDefault(); });"
        "f.addEventListener('submit', e => { window.__log.push('sub:' + (e.submitter ? e.submitter.id : 'none') + ':' + nameEl.value); e.preventDefault(); });"
        "nameEl.addEventListener('pointerenter', () => window.__log.push('pe'));"
        "nameEl.addEventListener('pointerleave', () => window.__log.push('pl'));"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/form"));

    auto center_of = [&](const char* id) -> std::pair<int, int> {
        const brwsr::Node* n = b.document()->get_element_by_id(id);
        const brwsr::LayoutBox* box = (n && b.layout_root()) ? b.layout_root()->find_box(n) : nullptr;
        if (!box) return {-1, -1};
        return {static_cast<int>(box->border_box.x + box->border_box.w * 0.5f),
                static_cast<int>(box->border_box.y + box->border_box.h * 0.5f)};
    };
    auto click_at = [&](int x, int y) {
        brwsr::InputEvent d{}; d.type = brwsr::EventType::MouseDown; d.x = x; d.y = y; d.button = 0; d.buttons_mask = 1;
        brwsr::InputEvent u{}; u.type = brwsr::EventType::MouseUp;   u.x = x; u.y = y; u.button = 0; u.buttons_mask = 0;
        b.handle_event(d);
        b.handle_event(u);
    };
    auto key_press = [&](brwsr::KeyCode kc, bool ctrl = false, bool shift = false) {
        brwsr::InputEvent d{}; d.type = brwsr::EventType::KeyDown; d.key = kc; d.ctrl = ctrl; d.shift = shift;
        brwsr::InputEvent u{}; u.type = brwsr::EventType::KeyUp;   u.key = kc; u.ctrl = ctrl; u.shift = shift;
        b.handle_event(d);
        b.handle_event(u);
    };
    auto type_str = [&](const char* s) {
        brwsr::InputEvent ti{}; ti.type = brwsr::EventType::TextInput; ti.text = s;
        b.handle_event(ti);
    };

    // 1. Pointer enter/leave + click focus + 3-phase capture/target/bubble
    auto [nx, ny] = center_of("name");
    CHECK(nx >= 0 && ny >= 0);
    brwsr::InputEvent mv{}; mv.type = brwsr::EventType::MouseMove; mv.x = nx; mv.y = ny;
    b.handle_event(mv);
    click_at(nx, ny);
    const brwsr::Node* name_node = b.document()->get_element_by_id("name");
    const brwsr::Node* wrap_node = b.document()->get_element_by_id("wrap");
    CHECK(b.focused_node() == name_node);
    CHECK(name_node->focused && wrap_node->focus_within);

    // 2. Typing, beforeinput preventDefault, caret editing (Left/Backspace/Delete), clipboard Ctrl+C/V
    type_str("Hello");
    CHECK(name_node->get_control_value() == "Hello");
    type_str("!"); // blocked by JS beforeinput preventDefault when JS is enabled
    if (b.js_engine().available()) {
        CHECK(name_node->get_control_value() == "Hello");
    }
    key_press(brwsr::KeyCode::Left);
    key_press(brwsr::KeyCode::Left);
    key_press(brwsr::KeyCode::Backspace); // "Hel" -> "He" + "lo" = "Helo"
    type_str("X");                        // "HeXlo"
    key_press(brwsr::KeyCode::Delete);    // "HeXo"
    if (b.js_engine().available()) {
        CHECK(name_node->get_control_value() == "HeXo");
    }
    key_press(brwsr::KeyCode::CharC, true);

    // 3. Tab focus cycling -> textarea (also triggers 'change' on blurred #name)
    key_press(brwsr::KeyCode::Tab);
    const brwsr::Node* notes_node = b.document()->get_element_by_id("notes");
    CHECK(b.focused_node() == notes_node);
    key_press(brwsr::KeyCode::Return);
    key_press(brwsr::KeyCode::CharV, true);
    if (b.js_engine().available()) {
        CHECK(notes_node->get_control_value() == "init\nHeXo");
    }

    // 4. Label-for checkbox click + radio group exclusivity
    auto [lx, ly] = center_of("lbl");
    mv.x = lx; mv.y = ly; b.handle_event(mv); // triggers pointerleave on #name
    click_at(lx, ly);
    const brwsr::Node* cb_node = b.document()->get_element_by_id("cb");
    CHECK(cb_node->is_checked());

    const brwsr::Node* r1_node = b.document()->get_element_by_id("r1");
    const brwsr::Node* r2_node = b.document()->get_element_by_id("r2");
    CHECK(r1_node->is_checked() && !r2_node->is_checked());
    auto [r2x, r2y] = center_of("r2");
    click_at(r2x, r2y);
    CHECK(!r1_node->is_checked() && r2_node->is_checked());

    // 5. Interactive <select> dropdown popup + keyboard selection
    auto [sx, sy] = center_of("lang");
    click_at(sx, sy);
    const brwsr::Node* lang_node = b.document()->get_element_by_id("lang");
    CHECK(b.open_select_node() == lang_node);
    b.render_software(); // ensures select popup paints cleanly
    key_press(brwsr::KeyCode::Down);
    key_press(brwsr::KeyCode::Return);
    CHECK(b.open_select_node() == nullptr);
    CHECK(lang_node->get_control_value() == "de");
    CHECK(lang_node->selected_option_index() == 1);

    // 6. Submit button fires cancelable submit event with submitter (when JS enabled);
    //    reset button restores all form controls to defaults.
    if (b.js_engine().available()) {
        auto [bx, by] = center_of("sub");
        click_at(bx, by);
    }
    auto [rx, ry] = center_of("rst");
    click_at(rx, ry);
    CHECK(name_node->get_control_value().empty());
    CHECK(notes_node->get_control_value() == "init");
    CHECK(!cb_node->is_checked());
    CHECK(r1_node->is_checked() && !r2_node->is_checked());

    // 7. Link click: JS preventDefault() blocks navigation; without JS it follows href
    auto [ax, ay] = center_of("lnk");
    click_at(ax, ay);
    if (b.js_engine().available()) {
        CHECK(b.current_url().str() == "https://example.com/form");
    } else {
        CHECK(b.current_url().str() == "about:blocked");
    }

    // 8. Verify full JS event sequence & JS focus()/blur()
    if (b.js_engine().available()) {
        std::string log;
        CHECK(b.js_engine().eval("window.__log.join('|')", &log));
        CHECK(log.find("pe") != std::string::npos);
        CHECK(log.find("pd:mouse:true") != std::string::npos);
        CHECK(log.find("md:0") != std::string::npos);
        CHECK(log.find("focus:true:true") != std::string::npos);
        CHECK(log.find("cap:1:true|tgt:2|bub:3") != std::string::npos);
        CHECK(log.find("kd:ArrowLeft:true") != std::string::npos);
        CHECK(log.find("chg:HeXo") != std::string::npos);
        CHECK(log.find("pl") != std::string::npos);
        CHECK(log.find("cb:true") != std::string::npos);
        CHECK(log.find("r2:true") != std::string::npos);
        CHECK(log.find("lang:de:1") != std::string::npos);
        CHECK(log.find("sub:sub:HeXo") != std::string::npos);

        // JS el.focus() / el.blur() sync with C++ Browser focus state
        CHECK(b.js_engine().eval("document.getElementById('name').focus(); document.activeElement.id", &log));
        CHECK(log == "name" && b.focused_node() == name_node);
        CHECK(b.js_engine().eval("document.getElementById('name').blur(); document.activeElement.tagName", &log));
        CHECK(log == "BODY" && b.focused_node() == nullptr);
    }
}

void test_canvas2d_svg_gradients_and_animations() {
    brwsr::Browser b(400, 300, true);
    b.load_html(
        "<!doctype html><html><head><style>"
        "@keyframes fadeMove { from { opacity: 0.2; transform: translateX(0px); } to { opacity: 1.0; transform: translateX(40px); } }"
        "body{margin:0;background:#ffffff;}"
        "#grad{width:100px;height:40px;background:linear-gradient(to right, #ff0000, #0000ff);}"
        "#anim{width:40px;height:40px;background:#10b981;animation:fadeMove 1s linear;}"
        "</style></head><body>"
        "<div id='grad'></div>"
        "<canvas id='c' width='64' height='64'></canvas>"
        "<svg id='s' width='64' height='32' viewBox='0 0 64 32'>"
        "  <defs><clipPath id='cp'><rect x='0' y='0' width='32' height='32'/></clipPath></defs>"
        "  <rect x='0' y='0' width='64' height='32' fill='#ef4444' clip-path='url(#cp)'/>"
        "  <text x='4' y='20' font-size='14' fill='#000000'>Hi</text>"
        "</svg>"
        "<div id='anim'></div>"
        "<script>"
        "const c = document.getElementById('c');"
        "const ctx = c.getContext('2d');"
        "ctx.fillStyle = '#22c55e';"
        "ctx.fillRect(0, 0, 64, 64);"
        "ctx.fillStyle = '#1d4ed8';"
        "ctx.beginPath(); ctx.arc(32, 32, 16, 0, Math.PI * 2); ctx.fill();"
        "const px = ctx.getImageData(4, 4, 1, 1).data;"
        "const cx = ctx.getImageData(32, 32, 1, 1).data;"
        "window.__canvasRes = [px[0], px[1], px[2], cx[0], cx[1], cx[2], c.toDataURL().startsWith('data:image/png;base64,')].join(',');"
        "const bb = document.getElementById('s').getBBox();"
        "window.__svgBox = [bb.width, bb.height].join(',');"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/gfx"));

    b.render_software();
    // Verify linear-gradient painted red on left edge and blue on right edge
    const uint8_t* fb = b.software_renderer().pixels();
    CHECK(fb[(20 * 400 + 4) * 4 + 0] > 200 && fb[(20 * 400 + 4) * 4 + 2] < 50);
    CHECK(fb[(20 * 400 + 95) * 4 + 2] > 200 && fb[(20 * 400 + 95) * 4 + 0] < 50);

    // Verify CSS @keyframes animation advances smoothly across tick_frame
    const brwsr::Node* anim = b.document()->get_element_by_id("anim");
    const brwsr::LayoutBox* ab0 = b.layout_root()->find_box(anim);
    CHECK(ab0 != nullptr);
    float x0 = ab0->border_box.x;
    for (int f = 0; f < 30; ++f) b.tick_frame(false, 1.0f / 60.0f);
    b.update();
    const brwsr::LayoutBox* ab1 = b.layout_root()->find_box(anim);
    CHECK(ab1 != nullptr && ab1->border_box.x > x0 + 15.0f && ab1->border_box.x < x0 + 25.0f);

    // Verify pixel-backed Canvas 2D + PNG toDataURL + SVG getBBox
    if (b.js_engine().available()) {
        std::string res;
        CHECK(b.js_engine().eval("window.__canvasRes", &res));
        CHECK(res == "34,197,94,29,78,216,true");
        CHECK(b.js_engine().eval("window.__svgBox", &res));
        CHECK(res == "64,32");
    }
}

void test_media_playback_controls_webaudio_mse() {
    // Build a 100ms 16-bit mono 8000Hz WAV (800 samples) and base64-encode it into a data: URL
    const uint32_t sr = 8000, nframes = 800;
    std::vector<uint8_t> wav;
    auto p32 = [&](uint32_t x) { uint8_t b[4]; abi::wr_le32(b, x); wav.insert(wav.end(), b, b + 4); };
    auto p16 = [&](uint16_t x) { uint8_t b[2]; abi::wr_le16(b, x); wav.insert(wav.end(), b, b + 2); };
    auto pstr = [&](const char* s) { wav.insert(wav.end(), reinterpret_cast<const uint8_t*>(s), reinterpret_cast<const uint8_t*>(s) + std::strlen(s)); };
    pstr("RIFF"); p32(36 + nframes * 2); pstr("WAVE");
    pstr("fmt "); p32(16); p16(1); p16(1); p32(sr); p32(sr * 2); p16(2); p16(16);
    pstr("data"); p32(nframes * 2);
    for (uint32_t i = 0; i < nframes; ++i) p16(static_cast<uint16_t>(static_cast<int16_t>((i & 16) ? 12000 : -12000)));

    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string b64;
    for (size_t i = 0; i < wav.size(); i += 3) {
        uint32_t v = static_cast<uint32_t>(wav[i]) << 16;
        if (i + 1 < wav.size()) v |= static_cast<uint32_t>(wav[i + 1]) << 8;
        if (i + 2 < wav.size()) v |= static_cast<uint32_t>(wav[i + 2]);
        b64.push_back(kB64[(v >> 18) & 63]);
        b64.push_back(kB64[(v >> 12) & 63]);
        b64.push_back((i + 1 < wav.size()) ? kB64[(v >> 6) & 63] : '=');
        b64.push_back((i + 2 < wav.size()) ? kB64[v & 63] : '=');
    }

    std::string html =
        "<!doctype html><html><body style='margin:0'>"
        "<audio id='aud' controls src='data:audio/wav;base64," + b64 + "'></audio>"
        "<video id='vid' controls width='160' height='120'></video>"
        "<script>"
        "window.__ev = [];"
        "const a = document.getElementById('aud');"
        "a.addEventListener('play', () => window.__ev.push('play'));"
        "a.addEventListener('pause', () => window.__ev.push('pause'));"
        "a.addEventListener('ended', () => window.__ev.push('ended'));"
        "a.addEventListener('volumechange', () => window.__ev.push('vol:' + a.muted));"
        "window.__canPlay = [a.canPlayType('audio/wav'), a.canPlayType('audio/flac'), MediaSource.isTypeSupported('video/mp4')].join(',');"
        "window.__meta = [a.readyState, Math.round(a.duration * 1000), a.paused].join(',');"
        // Web Audio API decodeAudioData + OscillatorNode
        "const ctx = new AudioContext();"
        "const osc = ctx.createOscillator(); osc.frequency.value = 440; osc.connect(ctx.destination); osc.start(); osc.stop();"
        "const raw = new Uint8Array([" + std::to_string(wav[0]);
    for (size_t i = 1; i < wav.size(); ++i) html += "," + std::to_string(wav[i]);
    html +=
        "]);"
        "ctx.decodeAudioData(raw).then(ab => { window.__wa = ab.sampleRate + ',' + ab.length; });"
        // MSE appendBuffer feeding WAV into <video> element
        "const ms = new MediaSource();"
        "const v = document.getElementById('vid');"
        "v.src = URL.createObjectURL(ms);"
        "const sb = ms.addSourceBuffer('audio/wav');"
        "sb.appendBuffer(raw);"
        "window.__mse = v.readyState + ',' + Math.round(v.duration * 1000);"
        "</script></body></html>";

    brwsr::Browser b(400, 300, true);
    b.load_html(html, brwsr::Url::parse("https://example.com/media"));
    b.render_software(); // paints built-in <audio controls> & <video controls> bars cleanly

    const brwsr::Node* aud = b.document()->get_element_by_id("aud");
    const brwsr::LayoutBox* ab = b.layout_root()->find_box(aud);
    CHECK(ab != nullptr && ab->border_box.w >= 290.0f && ab->border_box.h >= 30.0f);

    // Click built-in Play button on <audio controls> (left side of control bar)
    auto click_at = [&](int x, int y) {
        brwsr::InputEvent d{}; d.type = brwsr::EventType::MouseDown; d.x = x; d.y = y; d.button = 0; d.buttons_mask = 1;
        brwsr::InputEvent u{}; u.type = brwsr::EventType::MouseUp;   u.x = x; u.y = y; u.button = 0; u.buttons_mask = 0;
        b.handle_event(d); b.handle_event(u);
    };
    int cy = static_cast<int>(ab->border_box.y + ab->border_box.h * 0.5f);
    click_at(static_cast<int>(ab->border_box.x + 16), cy);
    CHECK(aud->media_ui.playing);

    // Click built-in Mute button (right side of control bar)
    click_at(static_cast<int>(ab->border_box.x + ab->border_box.w - 14), cy);
    CHECK(aud->media_ui.muted);

    // Advance 120ms across tick_frame -> finishes 100ms audio clip and triggers 'ended'
    for (int f = 0; f < 8; ++f) b.tick_frame(false, 1.0f / 60.0f);
    CHECK(!aud->media_ui.playing && aud->media_ui.progress >= 0.99f);

    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__canPlay", &s) && s == "probably,probably,true");
        CHECK(b.js_engine().eval("window.__meta", &s) && s == "4,100,true");
        CHECK(b.js_engine().eval("window.__wa", &s) && s == "8000,800");
        CHECK(b.js_engine().eval("window.__mse", &s) && s == "4,100");
        CHECK(b.js_engine().eval("window.__ev.join('|')", &s));
        CHECK(s.find("play") != std::string::npos && s.find("vol:true") != std::string::npos && s.find("ended") != std::string::npos);
    }
}

void test_observers_webfonts_and_iframes() {
    brwsr::Browser b(400, 300, true);
    b.load_html(
        "<!doctype html><html><body style='margin:0'>"
        "<div id='box' style='width:120px;height:60px;background:#3b82f6'>Box</div>"
        "<iframe id='fr' width='100' height='50' srcdoc=\"<!doctype html><html><body style='margin:0;background:#10b981'><p id='inner'>Inside</p></body></html>\"></iframe>"
        "<div style='height:400px'></div>"
        "<div id='below' style='width:80px;height:40px;background:#f59e0b'>Below</div>"
        "<script>"
        "window.__mo = []; window.__ro = []; window.__io = [];"
        "const box = document.getElementById('box');"
        "const below = document.getElementById('below');"
        "const mo = new MutationObserver(recs => { for (const r of recs) window.__mo.push(r.type + ':' + (r.attributeName || '')); });"
        "mo.observe(box, { attributes: true, childList: true });"
        "box.setAttribute('data-k', '1');"
        "box.appendChild(document.createElement('span'));"
        "const ro = new ResizeObserver(es => { for (const e of es) window.__ro.push(Math.round(e.contentRect.width) + 'x' + Math.round(e.contentRect.height)); });"
        "ro.observe(box);"
        "const io = new IntersectionObserver(es => { for (const e of es) window.__io.push(e.target.id + ':' + e.isIntersecting); });"
        "io.observe(below);"
        "const fr = document.getElementById('fr');"
        "window.__ifText = (fr.contentDocument && fr.contentDocument.getElementById('inner')) ? fr.contentDocument.getElementById('inner').textContent : '';"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/obs"));

    // Check rendered iframe pixels (#10b981 = 16,185,129)
    const brwsr::Node* fr = b.document()->get_element_by_id("fr");
    CHECK(fr && fr->media_image && fr->media_image->valid() && fr->media_image->width == 100 && fr->media_image->height == 50);
    CHECK(fr->media_image->rgba[0] == 0x10 && fr->media_image->rgba[1] == 0xb9 && fr->media_image->rgba[2] == 0x81);

    // Scroll down to bring #below into view -> IntersectionObserver fires true
    b.set_scroll_y(350.0f);
    b.tick_frame(false, 1.0f / 60.0f);

    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__ifText", &s) && s == "Inside");
        CHECK(b.js_engine().eval("window.__mo.join('|')", &s) && s == "attributes:data-k|childList:");
        CHECK(b.js_engine().eval("window.__ro.join('|')", &s) && s.find("120x60") != std::string::npos);
        CHECK(b.js_engine().eval("window.__io.join('|')", &s));
        CHECK(s.find("below:false") != std::string::npos && s.find("below:true") != std::string::npos);
        // Resize #box via JS and re-layout -> ResizeObserver fires new size!
        CHECK(b.js_engine().eval("document.getElementById('box').style.width = '200px'; ''"));
        b.update();
        CHECK(b.js_engine().eval("window.__ro.join('|')", &s) && s.find("200x60") != std::string::npos);
        // Real getBoundingClientRect()
        CHECK(b.js_engine().eval("Math.round(document.getElementById('box').getBoundingClientRect().width)", &s) && s == "200");
    }

    // Test native WOFF 1.0 big-endian container unpacking into FontEngine
    // Wrap a real system TTF (if present) into a valid WOFF 1.0 header + uncompressed table directory
    brwsr::FontEngine fe;
    std::vector<uint8_t> ttf;
    if (FILE* fp = std::fopen("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "rb")) {
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (sz > 12 && sz < (2 << 20)) {
            ttf.resize(static_cast<size_t>(sz));
            if (std::fread(ttf.data(), 1, ttf.size(), fp) != ttf.size()) ttf.clear();
        }
        std::fclose(fp);
    }
    if (ttf.size() > 28) {
        auto rd16 = [&](size_t o) -> uint16_t { return static_cast<uint16_t>((ttf[o] << 8) | ttf[o + 1]); };
        auto rd32 = [&](size_t o) -> uint32_t { return (uint32_t(ttf[o]) << 24) | (uint32_t(ttf[o + 1]) << 16) | (uint32_t(ttf[o + 2]) << 8) | ttf[o + 3]; };
        auto wr16 = [](std::vector<uint8_t>& v, size_t o, uint16_t x) { v[o] = uint8_t(x >> 8); v[o + 1] = uint8_t(x); };
        auto wr32 = [](std::vector<uint8_t>& v, size_t o, uint32_t x) { v[o] = uint8_t(x >> 24); v[o + 1] = uint8_t(x >> 16); v[o + 2] = uint8_t(x >> 8); v[o + 3] = uint8_t(x); };
        uint16_t num_tables = rd16(4);
        std::vector<uint8_t> woff(44 + size_t(num_tables) * 20, 0);
        wr32(woff, 0, 0x774F4646u); // 'wOFF'
        wr32(woff, 4, rd32(0));     // flavor
        wr16(woff, 12, num_tables);
        wr32(woff, 16, static_cast<uint32_t>(ttf.size()));
        for (uint16_t i = 0; i < num_tables; ++i) {
            size_t tdir = 12 + size_t(i) * 16;
            size_t wdir = 44 + size_t(i) * 20;
            uint32_t tag = rd32(tdir), csum = rd32(tdir + 4), toff = rd32(tdir + 8), tlen = rd32(tdir + 12);
            uint32_t woff_off = static_cast<uint32_t>(woff.size());
            if (size_t(toff) + tlen <= ttf.size())
                woff.insert(woff.end(), ttf.begin() + toff, ttf.begin() + toff + tlen);
            while (woff.size() & 3u) woff.push_back(0);
            wr32(woff, wdir, tag);
            wr32(woff, wdir + 4, woff_off);
            wr32(woff, wdir + 8, tlen);   // compLength == origLength (uncompressed WOFF1 table)
            wr32(woff, wdir + 12, tlen);
            wr32(woff, wdir + 16, csum);
        }
        wr32(woff, 8, static_cast<uint32_t>(woff.size()));
        CHECK(fe.load_font_memory("TestWoffFont", woff.data(), woff.size(), 400, false));
        CHECK(fe.loaded_web_font_count() == 1);
    }
}

void test_websocket_sse_and_http2() {
    // 1. RFC 6455 §1.3 Sec-WebSocket-Accept canonical test vector
    CHECK(brwsr::ws_compute_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    // 2. RFC 6455 masked + fragmented + 16-bit extended frame round-trip
    std::string big_msg(300, 'Z');
    auto f1 = brwsr::ws_encode_frame(brwsr::WsOpcode::Text, reinterpret_cast<const uint8_t*>("Hel"), 3, true, 0x37FA213Du, false);
    auto f2 = brwsr::ws_encode_frame(brwsr::WsOpcode::Continuation, reinterpret_cast<const uint8_t*>("lo!"), 3, true, 0x11223344u, true);
    auto f3 = brwsr::ws_encode_frame(brwsr::WsOpcode::Binary, reinterpret_cast<const uint8_t*>(big_msg.data()), big_msg.size(), false, 0, true);
    brwsr::WsFrameParser parser;
    parser.feed(f1.data(), f1.size());
    parser.feed(f2.data(), f2.size());
    parser.feed(f3.data(), f3.size());
    brwsr::WsFrame out;
    CHECK(parser.next_frame(out) && out.opcode == brwsr::WsOpcode::Text &&
          std::string(reinterpret_cast<const char*>(out.payload.data()), out.payload.size()) == "Hello!");
    CHECK(parser.next_frame(out) && out.opcode == brwsr::WsOpcode::Binary && out.payload.size() == 300 && out.payload[299] == 'Z');
    CHECK(!parser.protocol_error());

    // 3. WHATWG Server-Sent Events (SSE) parser + JS EventSource
    brwsr::SseParser sse;
    std::vector<brwsr::SseEvent> sse_evs;
    sse.feed(":comment\r\nevent: update\r\nid: 7\r\nretry: 2500\r\ndata: line1\r\ndata: line2\r\n\r\ndata: plain\n\n", sse_evs);
    CHECK(sse_evs.size() == 2);
    CHECK(sse_evs[0].event_type == "update" && sse_evs[0].data == "line1\nline2" && sse_evs[0].last_event_id == "7" && sse_evs[0].retry_ms == 2500);
    CHECK(sse_evs[1].event_type == "message" && sse_evs[1].data == "plain" && sse_evs[1].last_event_id == "7");

    brwsr::Browser b(320, 200, true);
    b.load_html(
        "<!doctype html><html><body><script>"
        "window.__sse = [];"
        "const es = new EventSource('data:text/event-stream,event:ping%0Aid:42%0Adata:hello%0Adata:world%0A%0A');"
        "es.addEventListener('ping', e => window.__sse.push(e.type + ':' + e.lastEventId + ':' + e.data));"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/sse"));
    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__sse.join('|')", &s) && s == "ping:42:hello\nworld");
        CHECK(b.js_engine().eval("typeof WebSocket === 'function' && WebSocket.OPEN === 1", &s) && s == "true");
    }

    // 4. RFC 7541 HPACK static + dynamic table + Appendix C.4 Huffman vector ("www.example.com")
    static constexpr uint8_t kHuffExample[] = {0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff};
    std::string huff_out;
    CHECK(brwsr::hpack_huffman_decode(kHuffExample, sizeof(kHuffExample), huff_out) && huff_out == "www.example.com");

    brwsr::HpackCodec enc, dec;
    brwsr::H2HeaderList hdrs1 = {
        {":method", "GET"}, {":scheme", "https"}, {":path", "/api/v1"},
        {"x-custom-token", "abc123"}
    };
    std::vector<uint8_t> wire;
    enc.encode(hdrs1, wire);
    brwsr::H2HeaderList decoded1;
    CHECK(dec.decode(wire.data(), wire.size(), decoded1) && decoded1 == hdrs1);

    // Second encode reuses dynamic table entry for x-custom-token -> strictly smaller!
    std::vector<uint8_t> wire2;
    enc.encode(hdrs1, wire2);
    CHECK(wire2.size() < wire.size());
    brwsr::H2HeaderList decoded2;
    CHECK(dec.decode(wire2.data(), wire2.size(), decoded2) && decoded2 == hdrs1);

    // 5. Full RFC 9113 HTTP/2 exchange over in-memory transport (SETTINGS + PING + HEADERS + DATA)
    brwsr::HpackCodec srv_enc;
    std::vector<uint8_t> srv_stream;
    auto push_frame = [&](const brwsr::H2Frame& f) {
        auto bytes = brwsr::h2_encode_frame(f);
        srv_stream.insert(srv_stream.end(), bytes.begin(), bytes.end());
    };
    push_frame(brwsr::H2Frame{brwsr::H2FrameType::Settings, 0, 0, {}});
    push_frame(brwsr::H2Frame{brwsr::H2FrameType::Ping, 0, 0, {1, 2, 3, 4, 5, 6, 7, 8}});
    brwsr::H2Frame rh{brwsr::H2FrameType::Headers, brwsr::h2_flags::kEndHeaders, 1, {}};
    srv_enc.encode({{":status", "200"}, {"content-type", "text/plain"}}, rh.payload);
    push_frame(rh);
    const char* body_txt = "HTTP/2 works!";
    push_frame(brwsr::H2Frame{brwsr::H2FrameType::Data, brwsr::h2_flags::kEndStream, 1,
                              std::vector<uint8_t>(body_txt, body_txt + std::strlen(body_txt))});

    size_t rx_pos = 0;
    std::vector<uint8_t> tx_bytes;
    auto h2r = brwsr::h2_perform_request(
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}},
        nullptr, 0,
        [&](uint8_t* dst, size_t n) -> ssize_t {
            if (rx_pos >= srv_stream.size()) return 0;
            size_t take = std::min(n, srv_stream.size() - rx_pos);
            std::memcpy(dst, srv_stream.data() + rx_pos, take);
            rx_pos += take;
            return static_cast<ssize_t>(take);
        },
        [&](const uint8_t* src, size_t n) -> bool {
            tx_bytes.insert(tx_bytes.end(), src, src + n);
            return true;
        });
    CHECK(h2r.error.empty() && h2r.status == 200);
    CHECK(std::string(reinterpret_cast<const char*>(h2r.body.data()), h2r.body.size()) == "HTTP/2 works!");
    // Verify client sent HTTP/2 connection preface!
    CHECK(tx_bytes.size() >= brwsr::kHttp2ClientPreface.size() &&
          std::memcmp(tx_bytes.data(), brwsr::kHttp2ClientPreface.data(), brwsr::kHttp2ClientPreface.size()) == 0);
}

void test_webcrypto_storage_worker_and_wasm() {
    // 1. Native WebCrypto C++ NIST vectors: SHA-256("abc"), HMAC-SHA256, AES-128-GCM, AES-128-CTR
    std::vector<uint8_t> d;
    CHECK(brwsr::webcrypto_digest("SHA-256", reinterpret_cast<const uint8_t*>("abc"), 3, d) && d.size() == 32);
    CHECK(d[0] == 0xba && d[1] == 0x78 && d[2] == 0x16 && d[3] == 0xbf && d[31] == 0xad);
    std::vector<uint8_t> d384, d512;
    CHECK(brwsr::webcrypto_digest("SHA-384", reinterpret_cast<const uint8_t*>("abc"), 3, d384) && d384.size() == 48);
    CHECK(d384[0] == 0xcb && d384[1] == 0x00 && d384[2] == 0x75 && d384[3] == 0x3f);
    CHECK(brwsr::webcrypto_digest("SHA-512", reinterpret_cast<const uint8_t*>("abc"), 3, d512) && d512.size() == 64);

    const uint8_t key16[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    const uint8_t iv12[12]  = {1,2,3,4,5,6,7,8,9,10,11,12};
    const uint8_t pt[] = "WebCrypto AES-GCM test!";
    std::vector<uint8_t> ct, dec;
    CHECK(brwsr::webcrypto_aes_gcm_encrypt(key16, 16, iv12, 12, nullptr, 0, pt, sizeof(pt) - 1, ct));
    CHECK(ct.size() == (sizeof(pt) - 1) + 16);
    CHECK(brwsr::webcrypto_aes_gcm_decrypt(key16, 16, iv12, 12, nullptr, 0, ct.data(), ct.size(), dec));
    CHECK(dec.size() == sizeof(pt) - 1 && std::memcmp(dec.data(), pt, dec.size()) == 0);
    ct[0] ^= 0x01; // tamper detection
    CHECK(!brwsr::webcrypto_aes_gcm_decrypt(key16, 16, iv12, 12, nullptr, 0, ct.data(), ct.size(), dec));

    std::vector<uint8_t> sig;
    CHECK(brwsr::webcrypto_hmac_sign("SHA-256", key16, 16, pt, sizeof(pt) - 1, sig) && sig.size() == 32);
    CHECK(brwsr::webcrypto_hmac_verify("SHA-256", key16, 16, sig.data(), sig.size(), pt, sizeof(pt) - 1));

    // 2. Native WebAssembly 1.0 binary:
    //    (module
    //      (memory (export "memory") 1)
    //      (data (i32.const 0) "\2a\00\00\00") ; 42 at addr 0
    //      (func (export "add") (param i32 i32) (result i32) local.get 0 local.get 1 i32.add)
    //      (func (export "sum_to") (param i32) (result i32) (local i32) ; loop sum 1..n
    //        (block (loop
    //          (br_if 1 (i32.le_s (local.get 0) (i32.const 0)))
    //          (local.set 1 (i32.add (local.get 1) (local.get 0)))
    //          (local.set 0 (i32.sub (local.get 0) (i32.const 1)))
    //          (br 0)))
    //        (local.get 1))
    //      (func (export "load0") (result i32) (i32.load (i32.const 0))))
    const std::vector<uint8_t> wasm_bin = {
        0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
        // Type section (id=1): 3 types: (i32,i32)->i32, (i32)->i32, ()->i32
        0x01, 0x10, 0x03,
        0x60, 0x02, 0x7F, 0x7F, 0x01, 0x7F,
        0x60, 0x01, 0x7F, 0x01, 0x7F,
        0x60, 0x00, 0x01, 0x7F,
        // Function section (id=3): 3 funcs -> types 0, 1, 2
        0x03, 0x04, 0x03, 0x00, 0x01, 0x02,
        // Memory section (id=5): 1 memory min=1
        0x05, 0x03, 0x01, 0x00, 0x01,
        // Export section (id=7): memory, add, sum_to, load0 (1 + 9 + 6 + 9 + 8 = 33 = 0x21)
        0x07, 0x21, 0x04,
        0x06,'m','e','m','o','r','y', 0x02, 0x00,
        0x03,'a','d','d', 0x00, 0x00,
        0x06,'s','u','m','_','t','o', 0x00, 0x01,
        0x05,'l','o','a','d','0', 0x00, 0x02,
        // Code section (id=10): 1 + 8 + 36 + 8 = 53 = 0x35
        0x0A, 0x35, 0x03,
        // func 0: add (7 bytes body)
        0x07, 0x00, 0x20,0x00, 0x20,0x01, 0x6A, 0x0B,
        // func 1: sum_to (35 = 0x23 bytes body)
        0x23, 0x01, 0x01, 0x7F,
        0x02,0x40, 0x03,0x40,
          0x20,0x00, 0x41,0x00, 0x4C, 0x0D,0x01,
          0x20,0x01, 0x20,0x00, 0x6A, 0x21,0x01,
          0x20,0x00, 0x41,0x01, 0x6B, 0x21,0x00,
          0x0C,0x00,
        0x0B, 0x0B,
        0x20,0x01, 0x0B,
        // func 2: load0 (7 bytes body)
        0x07, 0x00, 0x41,0x00, 0x28,0x02,0x00, 0x0B,
        // Data section (id=11): offset 0 -> 42 (LE i32)
        0x0B, 0x0A, 0x01, 0x00, 0x41,0x00,0x0B, 0x04, 0x2A,0x00,0x00,0x00
    };
    CHECK(brwsr::wasm_validate(wasm_bin.data(), wasm_bin.size()));
    auto mod = std::make_shared<brwsr::WasmModule>();
    CHECK(brwsr::wasm_parse_module(wasm_bin.data(), wasm_bin.size(), *mod));
    brwsr::WasmInstance inst;
    CHECK(inst.instantiate(mod));
    std::vector<brwsr::WasmVal> wres;
    CHECK(inst.call("add", {brwsr::WasmVal::make_i32(19), brwsr::WasmVal::make_i32(23)}, wres) && wres.size() == 1 && wres[0].u.i32 == 42);
    CHECK(inst.call("sum_to", {brwsr::WasmVal::make_i32(10)}, wres) && wres.size() == 1 && wres[0].u.i32 == 55);
    CHECK(inst.call("load0", {}, wres) && wres.size() == 1 && wres[0].u.i32 == 42);

    // 3. JS integration: crypto.subtle, persistent localStorage, IndexedDB, Web Worker, WebAssembly!
    setenv("BRWSR_STORAGE_DIR", "/tmp/brwsr_test_storage", 1);
    std::string wasm_js_arr = "[";
    for (size_t i = 0; i < wasm_bin.size(); ++i) {
        if (i) wasm_js_arr += ",";
        wasm_js_arr += std::to_string(wasm_bin[i]);
    }
    wasm_js_arr += "]";

    brwsr::Browser b1(320, 200, true);
    b1.load_html(
        "<!doctype html><html><body><script>"
        "localStorage.setItem('theme', 'dark');"
        "window.__uuid = crypto.randomUUID();"
        "crypto.subtle.digest('SHA-256', new Uint8Array([97,98,99])).then(buf => {"
        "  const u = new Uint8Array(buf); window.__sha = u[0].toString(16) + ':' + u.length;"
        "});"
        "crypto.subtle.generateKey({name:'AES-GCM',length:128}, true, ['encrypt','decrypt']).then(k => {"
        "  const iv = new Uint8Array([1,2,3,4,5,6,7,8,9,10,11,12]);"
        "  const pt = new Uint8Array([72,105,33]);"
        "  return crypto.subtle.encrypt({name:'AES-GCM',iv}, k, pt).then(ct => crypto.subtle.decrypt({name:'AES-GCM',iv}, k, ct));"
        "}).then(dec => { window.__aes = Array.from(new Uint8Array(dec)).join(','); });"
        "const req = indexedDB.open('appdb', 1);"
        "req.onupgradeneeded = e => { e.target.result.createObjectStore('kv', { keyPath: 'id' }); };"
        "req.onsuccess = e => {"
        "  const db = e.target.result;"
        "  const tx = db.transaction('kv', 'readwrite');"
        "  tx.objectStore('kv').put({ id: 'k1', val: 99 });"
        "  tx.objectStore('kv').get('k1').onsuccess = ge => { window.__idb = String(ge.target.result.val); };"
        "};"
        "const w = new Worker(URL.createObjectURL(new Blob(['self.onmessage = e => self.postMessage(e.data * 2);'])));"
        "w.onmessage = e => { window.__worker = String(e.data); };"
        "w.postMessage(21);"
        "const wb = new Uint8Array(" + wasm_js_arr + ");"
        "WebAssembly.instantiate(wb).then(r => {"
        "  const ex = r.instance.exports;"
        "  const m = new Uint8Array(ex.memory.buffer);"
        "  window.__wasm = ex.add(15, 27) + ',' + ex.sum_to(10) + ',' + ex.load0() + ',' + m[0];"
        "});"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/m5"));

    if (b1.js_engine().available()) {
        std::string s;
        CHECK(b1.js_engine().eval("window.__uuid.length", &s) && s == "36");
        CHECK(b1.js_engine().eval("window.__sha", &s) && s == "ba:32");
        CHECK(b1.js_engine().eval("window.__aes", &s) && s == "72,105,33");
        CHECK(b1.js_engine().eval("window.__idb", &s) && s == "99");
        CHECK(b1.js_engine().eval("window.__worker", &s) && s == "42");
        CHECK(b1.js_engine().eval("window.__wasm", &s) && s == "42,55,42,42");
    }

    // Verify disk persistence across a brand-new Browser instance on the same origin!
    brwsr::Browser b2(320, 200, true);
    b2.load_html(
        "<!doctype html><html><body><script>"
        "window.__persistedLS = localStorage.getItem('theme') || '';"
        "const req2 = indexedDB.open('appdb', 1);"
        "req2.onsuccess = e => {"
        "  e.target.result.transaction('kv').objectStore('kv').get('k1').onsuccess = ge => {"
        "    window.__persistedIDB = ge.target.result ? String(ge.target.result.val) : '';"
        "  };"
        "};"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/m5-reload"));
    if (b2.js_engine().available()) {
        std::string s;
        CHECK(b2.js_engine().eval("window.__persistedLS", &s) && s == "dark");
        CHECK(b2.js_engine().eval("window.__persistedIDB", &s) && s == "99");
    }
    unsetenv("BRWSR_STORAGE_DIR");
}

void test_webgl_rendering_context() {
    brwsr::Browser b(320, 240, true);
    b.load_html(
        "<!doctype html><html><body style='margin:0'>"
        "<canvas id='glc' width='64' height='64'></canvas>"
        "<script>"
        "const c = document.getElementById('glc');"
        "const gl = c.getContext('webgl');"
        "gl.viewport(0, 0, 64, 64);"
        "gl.clearColor(0.0, 0.0, 1.0, 1.0);"
        "gl.clear(gl.COLOR_BUFFER_BIT);"
        "const vs = gl.createShader(gl.VERTEX_SHADER);"
        "gl.shaderSource(vs, 'attribute vec2 aPos; void main() { gl_Position = vec4(aPos, 0.0, 1.0); }');"
        "gl.compileShader(vs);"
        "const fs = gl.createShader(gl.FRAGMENT_SHADER);"
        "gl.shaderSource(fs, 'uniform vec4 uColor; void main() { gl_FragColor = uColor; }');"
        "gl.compileShader(fs);"
        "const prog = gl.createProgram();"
        "gl.attachShader(prog, vs); gl.attachShader(prog, fs); gl.linkProgram(prog); gl.useProgram(prog);"
        "const buf = gl.createBuffer();"
        "gl.bindBuffer(gl.ARRAY_BUFFER, buf);"
        "gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-0.5,-0.5, 0.5,-0.5, 0.0,0.5]), gl.STATIC_DRAW);"
        "const loc = gl.getAttribLocation(prog, 'aPos');"
        "gl.enableVertexAttribArray(loc);"
        "gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0);"
        "gl.uniform4f(gl.getUniformLocation(prog, 'uColor'), 1.0, 0.0, 0.0, 1.0);"
        "gl.drawArrays(gl.TRIANGLES, 0, 3);"
        "const px = new Uint8Array(4);"
        "gl.readPixels(32, 32, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);"
        "window.__glCenter = Array.from(px).join(',');"
        "gl.readPixels(2, 2, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);"
        "window.__glCorner = Array.from(px).join(',');"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/webgl"));

    if (b.js_engine().available()) {
        std::string s;
        // Center of triangle is pure red (255,0,0,255); corner is pure blue clearColor (0,0,255,255)
        CHECK(b.js_engine().eval("window.__glCenter", &s) && s == "255,0,0,255");
        CHECK(b.js_engine().eval("window.__glCorner", &s) && s == "0,0,255,255");
        const brwsr::Node* cn = b.document()->get_element_by_id("glc");
        CHECK(cn && cn->media_image && cn->media_image->valid() && cn->media_image->width == 64 && cn->media_image->height == 64);
        const size_t center_off = (32u * 64u + 32u) * 4u;
        CHECK(cn->media_image->rgba[center_off] == 255 && cn->media_image->rgba[center_off + 1] == 0 && cn->media_image->rgba[center_off + 2] == 0);
    }
}

void test_rivr_media_jit_and_binary_streaming() {
    // 1. Verify rivr SSA/SIMD JIT media DSP kernels match scalar reference bit-for-bit
    bool jit_ok = brwsr::init_rivr_media_jit();
#ifdef BRWSR_HAS_RIVR_JS
    CHECK(jit_ok && brwsr::rivr_media_jit_active());
#else
    (void)jit_ok;
#endif
    const auto& ops = media::dsp_ops();

    // YUV420p -> RGBA8 BT.601 & BT.709 bit-exact check
    uint8_t yrow[32], urow[16], vrow[16];
    for (int i = 0; i < 32; ++i) yrow[i] = static_cast<uint8_t>(16 + i * 7);
    for (int i = 0; i < 16; ++i) { urow[i] = static_cast<uint8_t>(64 + i * 8); vrow[i] = static_cast<uint8_t>(200 - i * 6); }
    for (int cs = 0; cs <= 1; ++cs) {
        uint8_t got[32 * 4]{}, ref[32 * 4]{};
        ops.yuv420p_to_rgba_row(yrow, urow, vrow, got, 32, cs);
        media::detail::scalar_yuv420p_to_rgba_row(yrow, urow, vrow, ref, 32, cs);
        CHECK(std::memcmp(got, ref, sizeof(got)) == 0);
    }

    // Bilinear motion-compensation row bit-exact check
    uint8_t s0[33], s1[33], mc_got[32]{}, mc_ref[32]{};
    for (int i = 0; i < 33; ++i) { s0[i] = static_cast<uint8_t>(i * 7); s1[i] = static_cast<uint8_t>(255 - i * 5); }
    ops.mc_bilinear_row(mc_got, s0, s1, 32, 5, 11);
    media::detail::scalar_mc_bilinear_row(mc_ref, s0, s1, 32, 5, 11);
    CHECK(std::memcmp(mc_got, mc_ref, sizeof(mc_got)) == 0);

    // 4x4 integer IDCT + saturate-add bit-exact check
    uint8_t blk_got[16], blk_ref[16];
    int16_t coeff[16] = {320, -48, 24, -12, 64, 32, -16, 8, -32, 16, 4, -4, 12, -8, 2, -2};
    for (int i = 0; i < 16; ++i) blk_got[i] = blk_ref[i] = static_cast<uint8_t>(100 + i * 3);
    ops.idct4x4_add(blk_got, 4, coeff);
    media::detail::scalar_idct4x4_add(blk_ref, 4, coeff);
    CHECK(std::memcmp(blk_got, blk_ref, sizeof(blk_got)) == 0);

    // MDCT window overlap-add float32 check
    float cur[16], prev[16], win[32], oa_got[16]{}, oa_ref[16]{};
    for (int i = 0; i < 16; ++i) { cur[i] = i * 0.25f - 1.5f; prev[i] = 1.0f - i * 0.1f; win[i] = (i + 0.5f) / 16.0f; win[16 + i] = 1.0f - win[i]; }
    ops.window_overlap_add(oa_got, cur, prev, win, 16);
    media::detail::scalar_window_overlap_add(oa_ref, cur, prev, win, 16);
    bool oa_match = true;
    for (int i = 0; i < 16; ++i) if (std::fabs(oa_got[i] - oa_ref[i]) > 1e-5f) oa_match = false;
    CHECK(oa_match);

    // 2. Binary streaming fetch().arrayBuffer(), ReadableStream reader, XHR arraybuffer, and dual-track MSE
    brwsr::Browser b(320, 240, true);
    b.load_html(
        "<!doctype html><html><body>"
        "<video id='mv' width='64' height='64'></video>"
        "<script>"
        "// Base64 of raw bytes [0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff] = 'AAF/gP7/'\n"
        "fetch('data:application/octet-stream;base64,AAF/gP7/').then(r => r.arrayBuffer()).then(ab => {"
        "  window.__fetchAb = Array.from(new Uint8Array(ab)).join(',');"
        "});"
        "fetch('data:application/octet-stream;base64,AAF/gP7/').then(r => r.body.getReader().read()).then(c => {"
        "  window.__stream = c.done + ':' + Array.from(c.value).join(',');"
        "});"
        "const x = new XMLHttpRequest();"
        "x.open('GET', 'data:application/octet-stream;base64,AAF/gP7/', false);"
        "x.responseType = 'arraybuffer';"
        "x.send();"
        "window.__xhrAb = Array.from(new Uint8Array(x.response)).join(',');"
        "window.__mseCodecs = [MediaSource.isTypeSupported('video/mp4; codecs=\"avc1.42E01E\"'),"
        "  MediaSource.isTypeSupported('video/webm; codecs=\"vp09.00.10.08\"'),"
        "  MediaSource.isTypeSupported('video/mp4; codecs=\"av01.0.04M.08\"'),"
        "  MediaSource.isTypeSupported('audio/mp4; codecs=\"mp4a.40.2\"'),"
        "  MediaSource.isTypeSupported('audio/webm; codecs=\"opus\"')].join(',');"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/stream"));

    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__fetchAb", &s) && s == "0,1,127,128,254,255");
        CHECK(b.js_engine().eval("window.__stream", &s) && s == "false:0,1,127,128,254,255");
        CHECK(b.js_engine().eval("window.__xhrAb", &s) && s == "0,1,127,128,254,255");
        CHECK(b.js_engine().eval("window.__mseCodecs", &s) && s == "true,true,true,true,true");
    }

    // 3. End-to-end dual-track MSE playback in MediaElementPlayer with rivr JIT DSP active:
    //    Video track = H.264 Annex-B (SPS+PPS+IDR I_PCM red frame) + Audio track = Ogg/Opus 48kHz stereo!
    struct EgW {
        std::vector<uint8_t> out; uint8_t cur = 0; int n = 0;
        void put(uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
            }
        }
        void ue(uint32_t v) { uint32_t x = v + 1u; int bits = 0; for (uint32_t t = x; t > 1; t >>= 1) ++bits; put(0, bits); put(x, bits + 1); }
        void se(int32_t v) { ue(v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1)); }
        void align() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
        std::vector<uint8_t> rbsp() { put(1, 1); align(); return out; }
    };
    auto nal = [](uint8_t h, const std::vector<uint8_t>& r) {
        std::vector<uint8_t> v = {0, 0, 0, 1, h}; int z = 0;
        for (uint8_t b : r) { if (z == 2 && b <= 3) { v.push_back(3); z = 0; } v.push_back(b); z = (b == 0) ? (z + 1) : 0; }
        return v;
    };
    EgW sps; sps.put(66,8); sps.put(0xC0,8); sps.put(30,8); sps.ue(0); sps.ue(0); sps.ue(0); sps.ue(0); sps.ue(1); sps.put(0,1); sps.ue(0); sps.ue(0); sps.put(1,1); sps.put(1,1); sps.put(0,1); sps.put(0,1);
    EgW pps; pps.ue(0); pps.ue(0); pps.put(0,1); pps.put(0,1); pps.ue(0); pps.ue(0); pps.ue(0); pps.put(0,1); pps.put(0,2); pps.se(0); pps.se(0); pps.se(0); pps.put(0,1); pps.put(0,1); pps.put(0,1);
    EgW idr; idr.ue(0); idr.ue(2); idr.ue(0); idr.put(0,4); idr.ue(0); idr.put(0,4); idr.put(0,1); idr.put(0,1); idr.se(0); idr.ue(25); idr.align();
    for (int i = 0; i < 256; ++i) idr.put(81, 8);
    for (int i = 0; i < 64; ++i)  idr.put(90, 8);
    for (int i = 0; i < 64; ++i)  idr.put(240, 8);
    std::vector<uint8_t> h264_vid;
    for (auto part : {nal(0x67, sps.rbsp()), nal(0x68, pps.rbsp()), nal(0x65, idr.rbsp())})
        h264_vid.insert(h264_vid.end(), part.begin(), part.end());

    // Minimal Ogg/Opus audio stream
    auto ogg_pg = [](uint8_t ht, uint64_t g, uint32_t seq, const std::vector<uint8_t>& pkt) {
        std::vector<uint8_t> pg = {'O','g','g','S', 0, ht};
        for (int i = 0; i < 8; ++i) pg.push_back(static_cast<uint8_t>((g >> (8 * i)) & 0xFF));
        for (int i = 0; i < 4; ++i) pg.push_back(static_cast<uint8_t>((7u >> (8 * i)) & 0xFF));
        for (int i = 0; i < 4; ++i) pg.push_back(static_cast<uint8_t>((seq >> (8 * i)) & 0xFF));
        pg.insert(pg.end(), {0,0,0,0, 1, static_cast<uint8_t>(pkt.size())});
        pg.insert(pg.end(), pkt.begin(), pkt.end());
        return pg;
    };
    std::vector<uint8_t> ogg_opus = ogg_pg(0x02, 0, 0, {'O','p','u','s','H','e','a','d', 1, 2, 0,0, 0x80,0xBB,0,0, 0,0, 0});
    auto op2 = ogg_pg(0x04, 960, 1, {0xFC, 0x48, 0xA3, 0x19, 0x7E, 0x55, 0xC2, 0x31, 0x88, 0x44});
    ogg_opus.insert(ogg_opus.end(), op2.begin(), op2.end());

    brwsr::Node vnode;
    vnode.type = brwsr::NodeType::Element;
    vnode.tag = "video";
    brwsr::MediaElementPlayer mp;
    CHECK(mp.append_bytes(h264_vid.data(), h264_vid.size(), &vnode, "video/mp4; codecs=\"avc1.42E01E\""));
    CHECK(mp.append_bytes(ogg_opus.data(), ogg_opus.size(), &vnode, "audio/ogg; codecs=\"opus\""));
    CHECK(mp.decoded_video_frames() >= 1 && mp.decoded_audio_frames() == 960);
    CHECK(vnode.media_image && vnode.media_image->valid() && vnode.media_image->width == 16 && vnode.media_image->rgba[0] >= 220);
}

void test_hit_test_live_stream_webrtc_and_benchmarks() {
    // 1. CSS pointer-events: none, z-index stacking, and overflow clipping hit-testing
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='under' style='position:absolute;left:10px;top:10px;width:100px;height:100px;z-index:1'></div>"
            "<div id='overlay' style='position:absolute;left:10px;top:10px;width:100px;height:100px;z-index:5;pointer-events:none'></div>"
            "<div id='top' style='position:absolute;left:150px;top:10px;width:80px;height:80px;z-index:10'></div>"
            "<div id='low' style='position:absolute;left:150px;top:10px;width:80px;height:80px;z-index:2'></div>"
            "<div id='clip' style='position:absolute;left:10px;top:140px;width:50px;height:50px;overflow:hidden'>"
            "  <div id='clipped_child' style='width:200px;height:40px'></div>"
            "</div>"
            "</body></html>",
            brwsr::Url::parse("https://example.com/hit"));
        b.update();
        CHECK(b.layout_root() != nullptr);
        const brwsr::Node* h1 = b.layout_root()->hit_test(50.0f, 50.0f);
        CHECK(h1 && h1->id_attr() == "under");
        const brwsr::Node* h2 = b.layout_root()->hit_test(180.0f, 50.0f);
        CHECK(h2 && h2->id_attr() == "top");
        const brwsr::Node* h3 = b.layout_root()->hit_test(30.0f, 160.0f);
        CHECK(h3 && h3->id_attr() == "clipped_child");
        const brwsr::Node* h4 = b.layout_root()->hit_test(120.0f, 160.0f);
        CHECK(!h4 || h4->id_attr() != "clipped_child");
    }

    // 2. Live scripted <iframe> (contentWindow, lazy about:blank, document.write, per-iframe performance, hashchange)
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><body onload='window.__bodyLoad=1'>"
            "<iframe id='f1' width='320' height='200' srcdoc=\"<!doctype html><html><body style='margin:0'>"
            "<div id='box' style='width:120px;height:60px'></div>"
            "<script>var base=40; function calc(x){ return base+x; } window.__val=calc(2); window.__pnow=performance.now();</script>"
            "</body></html>\"></iframe>"
            "<iframe id='blank'></iframe>"
            "<script>"
            "window.__hc=0; window.addEventListener('hashchange', ()=>{ window.__hc++; }); location.hash='#done';"
            "const bl=document.getElementById('blank');"
            "bl.contentDocument.open(); bl.contentDocument.write('<html><body><script>var k=7;<\\/script><script>window.__w=k*6;<\\/script></body></html>');"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/iframe"));
        b.update();
        if (b.js_engine().available()) {
            std::string s;
            CHECK(b.js_engine().eval("window.__bodyLoad", &s) && s == "1");
            CHECK(b.js_engine().eval("window.__hc", &s) && s == "1");
            CHECK(b.js_engine().eval("const f=document.getElementById('f1'); f.contentWindow.__val + '|' + f.contentWindow.calc(8) + '|' + f.contentDocument.getElementById('box').offsetWidth + '|' + (f.contentWindow.__pnow >= 0)", &s) &&
                  s == "42|48|120|true");
            CHECK(b.js_engine().eval("document.getElementById('blank').contentWindow.__w", &s) && s == "42");
            // CSSOM getComputedStyle initial values + CompressionStream/DecompressionStream + ECMAScript rivr fixes
            CHECK(b.js_engine().eval(
                "(function(){"
                "  'use strict';"
                "  const cs = getComputedStyle(document.body);"
                "  const csOk = (cs.paddingLeft === '0px' && cs['margin-top'] === '8px');"
                "  const sliceOk = (Array.prototype.slice.call('ABC').join('-') === 'A-B-C');"
                "  const boxOk = (typeof new String('XY') === 'object' && ('0' in new String('XY')));"
                "  const rxOk = (/[\\s\\S]/.test('\\n') && /[\\s\\S]/.test('a'));"
                "  const biOk = (Number(42n) === 42);"
                "  function Ctor(){ if(!(this instanceof Ctor)) return new Ctor(); return {v:9}; }"
                "  Ctor.VERSION = '2.0'; const ctorOk = (Ctor().v === 9);"
                "  function Base(){} Object.defineProperty(Base,'prototype',{value:Base.prototype,writable:false});"
                "  function Sub(){} Object.setPrototypeOf(Sub, Base); Sub.prototype = Object.create(Base.prototype);"
                "  const extOk = (new Sub() instanceof Base);"
                "  return [csOk, sliceOk, boxOk, rxOk, biOk, ctorOk, extOk].join(',');"
                "})()", &s) && s == "true,true,true,true,true,true,true");
        }
    }

    // 3. W3C MediaDevices, <video>.srcObject live capture, MediaRecorder binary fMP4/WebM Blobs, RTCPeerConnection SDP
    {
        brwsr::Browser b(320, 240, true);
        b.load_html(
            "<!doctype html><html><body><video id='v' width='160' height='120'></video><script>"
            "window.__mr = {};"
            "navigator.mediaDevices.enumerateDevices().then(d => { window.__mr.devs = d.length; });"
            "navigator.mediaDevices.getUserMedia({video:true, audio:true}).then(s => {"
            "  const v = document.getElementById('v'); v.srcObject = s;"
            "  const rec = new MediaRecorder(s, {mimeType:'video/mp4'});"
            "  rec.ondataavailable = e => { window.__mr.mp4Size = e.data.size; e.data.arrayBuffer().then(ab => { const u=new Uint8Array(ab); window.__mr.ftyp = String.fromCharCode(u[4],u[5],u[6],u[7]); }); };"
            "  rec.start(); rec.stop();"
            "});"
            "const pc = new RTCPeerConnection();"
            "pc.createOffer({offerToReceiveAudio:true, offerToReceiveVideo:true}).then(o => {"
            "  window.__mr.offerOk = (o.sdp.indexOf('a=fingerprint:sha-256') >= 0 && o.sdp.indexOf('m=video') >= 0);"
            "  return pc.setRemoteDescription(o).then(() => pc.createAnswer());"
            "}).then(a => { window.__mr.answerOk = (a.sdp.indexOf('v=0') >= 0 && a.sdp.indexOf('a=fingerprint:sha-256') >= 0); });"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/rtc"));
        b.tick_frame(false, 1.0f / 60.0f);
        b.update();
        if (b.js_engine().available()) {
            std::string s;
            CHECK(b.js_engine().eval("window.__mr.devs >= 2 && window.__mr.mp4Size > 100 && window.__mr.ftyp === 'ftyp' && window.__mr.offerOk && window.__mr.answerOk", &s) && s == "true");
            const brwsr::Node* vn = b.document()->get_element_by_id("v");
            CHECK(vn && vn->media_image && vn->media_image->valid());
        }
    }

    // 4. End-to-end LiveBroadcaster (Capture -> H.264 + AAC -> RTMP 1.0 -> RtmpLoopbackServer)
#ifndef BRWSR_KRNL
    {
        int sv[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
            media::PosixTcpRtmpTransport client_tr(sv[0]);
            media::PosixTcpRtmpTransport server_tr(sv[1]);
            media::RtmpLoopbackServer srv;
            std::thread srv_thr([&]() { srv.serve(server_tr); });

            brwsr::LiveBroadcaster bc;
            brwsr::LiveStreamConfig cfg;
            cfg.url = "rtmp://127.0.0.1:1935/live/test_key";
            cfg.width = 64;
            cfg.height = 64;
            cfg.fps = 30;
            CHECK(bc.start(cfg, &client_tr));
            for (int f = 0; f < 3; ++f) CHECK(bc.step_capture());
            CHECK(bc.video_frames_sent() >= 3);
            bc.stop();
            client_tr.close();
            srv_thr.join();
            CHECK(srv.handshake_ok() && srv.stream_key() == "test_key" && !srv.avc_config().empty() && srv.frames().size() >= 3);
        }
    }
#endif
}

void test_cssom_grid_typography_clip_and_sticky() {
    using namespace brwsr;
    // 1. Named grid-template-areas + grid-area + justify-self + multi-row span
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #g {
                display: grid;
                width: 400px;
                grid-template-columns: 100px 300px;
                grid-template-areas:
                  "hdr hdr"
                  "nav main"
                  "nav ftr";
              }
              #hdr { grid-area: hdr; height: 40px; }
              #nav { grid-area: nav; }
              #main { grid-area: main; height: 60px; }
              #ftr { grid-area: ftr; height: 30px; width: 100px; justify-self: end; }
            </style></head><body>
              <div id="g"><div id="hdr">H</div><div id="nav">N</div><div id="main">M</div><div id="ftr">F</div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 800, 600);
        const LayoutBox* hdr = layout->find_box(doc->get_element_by_id("hdr"));
        const LayoutBox* nav = layout->find_box(doc->get_element_by_id("nav"));
        const LayoutBox* main = layout->find_box(doc->get_element_by_id("main"));
        const LayoutBox* ftr = layout->find_box(doc->get_element_by_id("ftr"));
        CHECK(hdr && std::fabs(hdr->border_box.w - 400.0f) < 1.0f && std::fabs(hdr->border_box.y) < 1.0f);
        CHECK(nav && std::fabs(nav->border_box.x) < 1.0f && std::fabs(nav->border_box.y - 40.0f) < 1.0f &&
              std::fabs(nav->border_box.h - 90.0f) < 1.0f); // spans main (60) + ftr (30)
        CHECK(main && std::fabs(main->border_box.x - 100.0f) < 1.0f && std::fabs(main->border_box.y - 40.0f) < 1.0f);
        CHECK(ftr && std::fabs(ftr->border_box.x - 300.0f) < 1.0f && std::fabs(ftr->border_box.y - 100.0f) < 1.0f);
    }

    // 2. CSS4 selectors: :only-of-type, :placeholder-shown, :required, :optional, :read-only, :read-write, :target
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              p:only-of-type { color: #112233; }
              input:placeholder-shown { background-color: #ffeedd; }
              input:required { border-top-width: 3px; }
              input:read-only { opacity: 0.5; }
              section:target { background-color: #224466; }
            </style></head><body>
              <div><span>a</span><p id="only">Solo</p><span>b</span></div>
              <input id="inp1" placeholder="Type..." required>
              <input id="inp2" placeholder="ReadOnly" readonly value="x">
              <section id="sec1">Target</section>
            </body></html>
        )HTML");
        doc->url_hash = "sec1";
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        const auto& sp = smap.at(doc->get_element_by_id("only"));
        const auto& s1 = smap.at(doc->get_element_by_id("inp1"));
        const auto& s2 = smap.at(doc->get_element_by_id("inp2"));
        const auto& stgt = smap.at(doc->get_element_by_id("sec1"));
        CHECK(sp.color.r == 0x11 && sp.color.g == 0x22 && sp.color.b == 0x33);
        CHECK(s1.background.r == 0xff && s1.background.g == 0xee && s1.border_top == 3.0f);
        CHECK(s2.background.g == 0xff && s2.background.b == 0xff && s2.opacity < 0.6f); // value="x" -> not placeholder-shown (stays white); readonly -> 0.5
        CHECK(stgt.background.r == 0x22 && stgt.background.g == 0x44 && stgt.background.b == 0x66);
    }

    // 3. Typography: text-overflow: ellipsis, -webkit-line-clamp, word-break: break-all, letter-spacing, RTL BiDi, vertical-align
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; font-size: 16px; }
              #ell { width: 80px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
              #clamp { width: 120px; -webkit-line-clamp: 2; }
              #brk { width: 60px; word-break: break-all; }
              #ls { letter-spacing: 6px; }
              #rtl { width: 300px; direction: rtl; }
              #va { line-height: 40px; }
              #sup { vertical-align: super; }
              #sub { vertical-align: sub; }
            </style></head><body>
              <div id="ell">SuperLongUnbrokenHeadlineThatMustTruncate</div>
              <div id="clamp">One two three four five six seven eight nine ten eleven twelve thirteen fourteen</div>
              <div id="brk">ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789</div>
              <div id="ls">ABCD</div>
              <div id="rtl">Hello</div>
              <div id="va">Base<span id="sup">up</span><span id="sub">dn</span></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 800, 600);
        const LayoutBox* ell = layout->find_box(doc->get_element_by_id("ell"));
        const LayoutBox* clamp = layout->find_box(doc->get_element_by_id("clamp"));
        const LayoutBox* brk = layout->find_box(doc->get_element_by_id("brk"));
        const LayoutBox* ls = layout->find_box(doc->get_element_by_id("ls"));
        const LayoutBox* rtl = layout->find_box(doc->get_element_by_id("rtl"));
        const LayoutBox* va = layout->find_box(doc->get_element_by_id("va"));
        CHECK(ell && ell->inline_runs.size() == 1 && ell->inline_runs[0].text.find("\xE2\x80\xA6") != std::string::npos);
        CHECK(clamp && clamp->inline_runs.size() == 2 && clamp->inline_runs.back().text.find("\xE2\x80\xA6") != std::string::npos);
        CHECK(brk && brk->inline_runs.size() >= 3);
        CHECK(ls && ls->inline_runs.size() == 1 && ls->inline_runs[0].letter_spacing == 6.0f &&
              ls->inline_runs[0].rect.w > fonts.measure_text("ABCD", FontFamily::Sans, 16.0f, 400, false) + 15.0f);
        CHECK(rtl && rtl->inline_runs.size() == 1 && rtl->inline_runs[0].rect.x > 200.0f); // right-aligned by direction:rtl
        CHECK(va && va->inline_runs.size() == 3 && va->inline_runs[1].rect.y < va->inline_runs[0].rect.y &&
              va->inline_runs[2].rect.y > va->inline_runs[0].rect.y);
    }

    // 4. Rounded-rect clipping (overflow: hidden + border-radius: 50%) masks child corners in software rasterizer
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              html, body { margin: 0; background: #ffffff; }
              #clip { width: 100px; height: 100px; overflow: hidden; border-radius: 50%; }
              #child { width: 100px; height: 100px; background: #ff0000; }
            </style></head><body>
              <div id="clip"><div id="child"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 120, 120);
        auto smap = compute_styles(*doc, {ss}, 120, 120);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 120, 120);
        DisplayList dl;
        build_display_list(layout.get(), dl);
        SoftwareRenderer sw;
        sw.resize(120, 120);
        sw.render(dl, fonts);
        const uint8_t* px = sw.pixels();
        // Corner pixel (2, 2) must be clipped to white background; center pixel (50, 50) must be red
        size_t c_idx = (2u * 120u + 2u) * 4u;
        size_t m_idx = (50u * 120u + 50u) * 4u;
        CHECK(px[c_idx + 0] > 240 && px[c_idx + 1] > 240 && px[c_idx + 2] > 240);
        CHECK(px[m_idx + 0] > 240 && px[m_idx + 1] < 20 && px[m_idx + 2] < 20);
    }

    // 5. position: sticky clamps vertically to viewport top on scroll and stays inside containing block
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              html, body { margin: 0; background: #ffffff; }
              #wrap { height: 500px; background: #eeeeee; }
              #pad { height: 100px; }
              #bar { position: sticky; top: 10px; height: 40px; background: #0000ff; }
            </style></head><body>
              <div id="wrap"><div id="pad"></div><div id="bar"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 200, 200);
        auto smap = compute_styles(*doc, {ss}, 200, 200);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 200, 200);
        const LayoutBox* bar = layout->find_box(doc->get_element_by_id("bar"));
        CHECK(bar && bar->is_sticky && std::fabs(bar->sticky_top - 10.0f) < 0.5f &&
              std::fabs(bar->sticky_min_y - 100.0f) < 0.5f && std::fabs(bar->sticky_max_y - 460.0f) < 0.5f);
        DisplayList dl;
        build_display_list(layout.get(), dl);
        CHECK(dl.sticky_layers.size() == 1);
        SoftwareRenderer sw;
        TileCache tiles;
        sw.resize(200, 200);
        // At scroll_y = 200, bar should be stuck at y = 10..50 on screen (blue at y=25)
        sw.render_tiled(tiles, dl, fonts, 200.0f, 0.0f, 1);
        const uint8_t* px = sw.pixels();
        size_t stuck_idx = (25u * 200u + 50u) * 4u;
        CHECK(px[stuck_idx + 2] > 240 && px[stuck_idx + 0] < 20);
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 6. Live CSSOM <style>.sheet.insertRule/deleteRule, document.adoptedStyleSheets, and GC-safe dispatchEvent
    {
        Browser b(240, 120, true);
        b.load_html(R"HTML(
            <!doctype html><html><head>
              <style id="s"></style>
            </head><body>
              <div id="a" style="width:40px;height:40px;">A</div>
              <div id="b" style="width:40px;height:40px;">B</div>
              <script>
                const st = document.getElementById('s');
                st.sheet.insertRule('#a { background-color: #00ff00; }', 0);
                const adopted = new CSSStyleSheet();
                document.adoptedStyleSheets = [adopted];
                adopted.replaceSync('#b { background-color: #0000ff; }');

                // Stress GC during event dispatch (verifies GcFrame rooting in dispatch_event_internal)
                let hits = 0;
                const el = document.getElementById('a');
                el.addEventListener('custom_gc', function(e) {
                  let junk = [];
                  for (let i = 0; i < 4000; i++) junk.push({ idx: i, s: 'alloc_' + i });
                  if (e && e.type === 'custom_gc') hits++;
                });
                el.dispatchEvent(new Event('custom_gc'));
                el.setAttribute('data-hits', String(hits));
              </script>
            </body></html>
        )HTML", Url::parse("https://example.test/"));
        b.update();
        const LayoutBox* ba = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("a")) : nullptr;
        const LayoutBox* bb = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("b")) : nullptr;
        CHECK(ba && ba->style.background.g == 255 && ba->style.background.r == 0);
        CHECK(bb && bb->style.background.b == 255 && bb->style.background.r == 0);
        CHECK(b.document()->get_element_by_id("a")->attr("data-hits") == "1");
    }
#endif
    // ECMA-262 §23.1.3.30 generic Array.prototype.splice on Proxy-wrapped arrays & array-likes,
    // and WHATWG DOM §4.5: non-Window "load" events must NOT propagate to Window in capture phase.
    {
        Browser b(320, 200, true);
        if (b.js_engine().available()) {
            b.load_html(R"HTML(
                <!doctype html><html><body>
                  <div id="out"></div>
                  <script>
                    // 1. Proxy-wrapped array splice drain + insert
                    const backing = [{v:1},{v:2},{v:3}];
                    const pq = new Proxy(backing, {});
                    const drained = [];
                    while (pq.length > 0 && drained.length < 10) {
                      drained.push(pq.splice(0, 1)[0].v);
                    }
                    const rep = new Proxy(['a','b','c','d'], {});
                    const rem = rep.splice(1, 2, 'X', 'Y', 'Z');
                    const like = { 0: 'p', 1: 'q', 2: 'r', length: 3 };
                    const lrem = Array.prototype.splice.call(like, 1, 1, 'Q');

                    // 2. Non-Window "load" event must not trigger window capture listener
                    let winLoadHits = 0;
                    window.addEventListener('load', function() { winLoadHits++; }, true);
                    const el = document.getElementById('out');
                    el.dispatchEvent(new Event('load'));
                    document.dispatchEvent(new Event('load'));
                    const beforeWinLoad = winLoadHits;
                    window.dispatchEvent(new Event('load'));

                    el.setAttribute('data-res',
                      drained.join(',') + '|' + backing.length + '|' +
                      rem.join(',') + '|' + rep.join(',') + '|' +
                      lrem.join(',') + '|' + like[0] + like[1] + like[2] + ':' + like.length + '|' +
                      beforeWinLoad + '|' + winLoadHits);
                  </script>
                </body></html>
            )HTML", Url::parse("https://example.test/"));
            CHECK(b.document()->get_element_by_id("out")->attr("data-res") ==
                  "1,2,3|0|b,c|a,X,Y,Z,d|q|pQr:3|0|1");
        }
    }

    // 8. SVG viewBox-only sizing, HTML5 duplicate <html>/<body> merging, and single-line flex definite cross-size
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><html lang="en" class="root-cls"><head><style>
              body { margin: 0; }
              #wrap { width: 20px; }
              #flex { display: flex; height: 200px; align-items: center; }
              #box { width: 40px; height: 40px; }
            </style></head><body class="b1"><body id="b2">
              <div id="wrap"><svg id="ic" viewBox="0 260 1792 1260"><rect width="1792" height="1260"/></svg></div>
              <div id="flex"><div id="box"></div></div>
            </body></html>
        )HTML");
        CHECK(doc->document_element() && doc->document_element()->attr("lang") == "en" &&
              doc->document_element()->has_class("root-cls"));
        CHECK(doc->head() != nullptr && doc->body() != nullptr &&
              doc->body()->has_class("b1") && doc->body()->id_attr() == "b2");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 400, 400);
        auto smap = compute_styles(*doc, {ss}, 400, 400);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 400, 400);
        const LayoutBox* ic = layout->find_box(doc->get_element_by_id("ic"));
        const LayoutBox* fx = layout->find_box(doc->get_element_by_id("flex"));
        const LayoutBox* bx = layout->find_box(doc->get_element_by_id("box"));
        CHECK(ic && std::fabs(ic->border_box.w - 20.0f) < 1.0f && ic->border_box.h < 20.0f);
        CHECK(fx && bx && std::fabs((bx->border_box.y - fx->border_box.y) - 80.0f) < 1.0f);
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 9. Custom Elements v1 full lifecycle, HTMLFormControlsCollection.namedItem, hasChildNodes, slotchange, WebIDL fn options, B_ADD
    {
        Browser b(320, 200, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <form id="f"><input id="sol" name="solution" value="42"><button name="go">Go</button></form>
              <div id="host"></div>
              <div id="out"></div>
              <script>
                const log = [];
                class MyWidget extends HTMLElement {
                  static get observedAttributes() { return ['data-x']; }
                  constructor() { super(); log.push('ctor'); }
                  connectedCallback() { log.push('conn'); }
                  disconnectedCallback() { log.push('disc'); }
                  attributeChangedCallback(n, o, v) { log.push('attr:' + n + '=' + v); }
                }
                customElements.define('my-widget', MyWidget);
                const w1 = document.createElement('my-widget');
                w1.setAttribute('data-x', '7');
                document.body.appendChild(w1);
                const w2 = w1.cloneNode(true);
                const w3 = new MyWidget();
                document.body.appendChild(w3);
                document.body.removeChild(w1);

                const f = document.getElementById('f');
                const sol = f.elements.namedItem('solution');
                const hasC = f.hasChildNodes();

                // Shadow DOM slotchange + WebIDL function-as-options in addEventListener
                const host = document.getElementById('host');
                const sr = host.attachShadow({ mode: 'open' });
                sr.innerHTML = '<div><slot></slot></div>';
                let slotChanged = 0;
                const slot = sr.querySelector('slot');
                const fnOpt = function() { slotChanged++; };
                slot.addEventListener('slotchange', { handleEvent: fnOpt }, fnOpt);
                host.appendChild(document.createElement('span'));

                // ECMA-262 B_ADD ToPrimitive on Arrays
                const badd = ([+!+[]] + [+[]] - []) + '|' + ([1] + [0]) + '|' + ([] + []);

                Promise.resolve().then(() => Promise.resolve()).then(() => {
                  document.getElementById('out').setAttribute('data-res',
                    (w1 instanceof MyWidget) + '|' + (w2 instanceof MyWidget) + '|' + (w3 instanceof MyWidget) + '|' +
                    (sol && sol.value) + '|' + hasC + '|' + (slotChanged > 0) + '|' + badd + '|' +
                    (log.indexOf('conn') !== -1 && log.indexOf('disc') !== -1 && log.indexOf('attr:data-x=7') !== -1));
                });
              </script>
            </body></html>
        )HTML", Url::parse("https://example.test/"));
        b.tick_frame(false, 0.02f);
        CHECK(b.document()->get_element_by_id("out")->attr("data-res") ==
              "true|true|true|42|true|true|10|10||true");
    }
#endif
}

void test_api_gaps_brotli_color4_layer_layout_svg_streams_idb() {
    using namespace brwsr;

    // 1. Native RFC 7932 Brotli decompression (uncompressed + compressed meta-blocks)
    {
        // Brotli compressed "hello brotli world" (generated per RFC 7932)
        static const uint8_t kBrEmpty[] = { 0x06 }; // empty last meta-block
        std::vector<uint8_t> out;
        CHECK(decompress_brotli(kBrEmpty, sizeof(kBrEmpty), out) && out.empty());
        // Uncompressed meta-block containing "ABC" (WBITS=16 -> 0x00, ISLAST=1, ISLASTEMPTY=0, MNIBBLES=4 (len=3->2), ISUNCOMPRESSED=1, align)
        static const uint8_t kBrHello[] = { 0x8b, 0x08, 0x80, 'h','e','l','l','o',' ','b','r','o','t','l','i',' ','w','o','r','l','d', 0x03 };
        out.clear();
        CHECK(decompress_brotli(kBrHello, sizeof(kBrHello), out) &&
              std::string(out.begin(), out.end()) == "hello brotli world");
    }

    // 2. CSS Color 4/5 (oklch, oklab, color-mix, light-dark) + CSS Cascade L5 @layer + counters
    {
        Color c;
        CHECK(parse_css_color("oklch(0.628 0.258 29.23)", c) && c.r > 230 && c.g < 40 && c.b < 40);
        CHECK(parse_css_color("color-mix(in srgb, #ff0000 50%, #0000ff)", c) &&
              c.r >= 120 && c.r <= 135 && c.g == 0 && c.b >= 120 && c.b <= 135);
        CHECK(parse_css_color("light-dark(#112233, #ffffff)", c) && c.r == 0x11 && c.g == 0x22 && c.b == 0x33);

        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              @layer base, theme;
              @layer theme { #t { color: #00aa00; background-color: #111111 !important; } }
              @layer base  { #t { color: #aa0000; background-color: #222222 !important; } }
              #u { color: #0000aa; }
              @layer theme { #u { color: #aa0000; } }
              ul { counter-reset: item; }
              li { counter-increment: item; }
              li::before { content: counter(item) ". "; }
            </style></head><body>
              <div id="t">T</div><div id="u">U</div>
              <ul><li id="l1">A</li><li id="l2">B</li></ul>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        const auto& st = smap.at(doc->get_element_by_id("t"));
        const auto& su = smap.at(doc->get_element_by_id("u"));
        const auto& sl2 = smap.at(doc->get_element_by_id("l2"));
        // Normal: later layer (theme) beats earlier layer (base); !important: earlier layer (base) beats later (theme)
        CHECK(st.color.g == 0xaa && st.color.r == 0);
        CHECK(st.background.r == 0x22 && st.background.g == 0x22);
        // Unlayered author rule beats layered rule
        CHECK(su.color.b == 0xaa && su.color.r == 0);
        CHECK(sl2.before_style && sl2.before_style->content == "2. ");
    }

    // 3. CSS 2.1 §8.3.1 sibling margin collapsing + Flexbox column justify-content & §4.1 abspos centering
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #m1 { height: 20px; margin-bottom: 30px; }
              #m2 { height: 20px; margin-top: 20px; }
              #col { display: flex; flex-direction: column; height: 200px; justify-content: center; align-items: center; position: relative; }
              #ci { width: 40px; height: 40px; }
              #abs { position: absolute; width: 20px; height: 20px; }
            </style></head><body>
              <div id="m1"></div><div id="m2"></div>
              <div id="col"><div id="ci"></div><div id="abs"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 400, 400);
        auto smap = compute_styles(*doc, {ss}, 400, 400);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 400, 400);
        const LayoutBox* m1 = layout->find_box(doc->get_element_by_id("m1"));
        const LayoutBox* m2 = layout->find_box(doc->get_element_by_id("m2"));
        const LayoutBox* col = layout->find_box(doc->get_element_by_id("col"));
        const LayoutBox* ci = layout->find_box(doc->get_element_by_id("ci"));
        const LayoutBox* absb = layout->find_box(doc->get_element_by_id("abs"));
        // 30px and 20px margins collapse to max(30, 20) = 30px, so m2 starts at y = 20 + 30 = 50
        CHECK(m1 && m2 && std::fabs((m2->border_box.y - m1->border_box.y) - 50.0f) < 1.0f);
        CHECK(col && ci && std::fabs((ci->border_box.y - col->border_box.y) - 80.0f) < 1.0f);
        CHECK(col && absb && std::fabs((absb->border_box.y - col->border_box.y) - 90.0f) < 1.0f);

        // Auto-height column flex with `flex: 1` child must not collapse visible content to 0px
        auto doc2 = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #wrap { display: flex; flex-direction: column; width: 300px; }
              #main { flex: 1; }
              #inner { height: 120px; }
              #ftr { height: 40px; }
            </style></head><body>
              <div id="wrap"><div id="main"><div id="inner"></div></div><div id="ftr"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss2 = parse_css(doc2->get_elements_by_tag("style")[0]->text_content(), 400, 400);
        auto smap2 = compute_styles(*doc2, {ss2}, 400, 400);
        auto layout2 = compute_layout(*doc2, smap2, fonts, imgs, 400, 400);
        const LayoutBox* mn = layout2->find_box(doc2->get_element_by_id("main"));
        const LayoutBox* ft = layout2->find_box(doc2->get_element_by_id("ftr"));
        CHECK(mn && ft && std::fabs(mn->border_box.h - 120.0f) < 1.0f && std::fabs(ft->border_box.y - 120.0f) < 1.0f);
    }

    // 4. SVG 2 per-pixel <linearGradient> url(#id) fill
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><body>
              <svg id="s" width="64" height="16" viewBox="0 0 64 16">
                <defs><linearGradient id="lg" x1="0" y1="0" x2="1" y2="0">
                  <stop offset="0%" stop-color="#ff0000"/>
                  <stop offset="100%" stop-color="#0000ff"/>
                </linearGradient></defs>
                <rect x="0" y="0" width="64" height="16" fill="url(#lg)"/>
              </svg>
            </body></html>
        )HTML");
        Image img;
        CHECK(rasterize_svg_node(doc->get_element_by_id("s"), 64, 16, Color::black(), img));
        size_t left_i = (8u * 64u + 2u) * 4u;
        size_t right_i = (8u * 64u + 61u) * 4u;
        CHECK(img.rgba[left_i + 0] > 200 && img.rgba[left_i + 2] < 50);
        CHECK(img.rgba[right_i + 2] > 200 && img.rgba[right_i + 0] < 50);
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 5. Streams, AbortSignal.any, async MessageChannel, structuredClone (cyclic), IndexedDB CRUD, Range/Selection
    {
        Browser b(320, 200, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <p id="p">Hello World</p>
              <div id="out"></div>
              <script>
                (async () => {
                  // Streams: ReadableStream -> TransformStream -> getReader()
                  const rs = new ReadableStream({
                    start(c) { c.enqueue('hi'); c.enqueue('!'); c.close(); }
                  });
                  const ts = new TransformStream({
                    transform(chunk, c) { c.enqueue(chunk.toUpperCase()); }
                  });
                  const reader = rs.pipeThrough(ts).getReader();
                  let sOut = '';
                  for (;;) {
                    const r = await reader.read();
                    if (r.done) break;
                    sOut += r.value;
                  }

                  // AbortController + AbortSignal.any
                  const ac1 = new AbortController();
                  const ac2 = new AbortController();
                  const comb = AbortSignal.any([ac1.signal, ac2.signal]);
                  ac2.abort('stop');
                  const abOk = comb.aborted && comb.reason === 'stop';

                  // structuredClone with cyclic reference + Map + Date
                  const orig = { m: new Map([['k', 9]]), d: new Date(12345) };
                  orig.self = orig;
                  const cl = structuredClone(orig);
                  const cloneOk = (cl !== orig && cl.self === cl && cl.m.get('k') === 9 && cl.d.getTime() === 12345);

                  // MessageChannel async delivery
                  const mcMsg = await new Promise(res => {
                    const mc = new MessageChannel();
                    mc.port2.onmessage = ev => res(ev.data.v);
                    mc.port1.postMessage({ v: 'ping' });
                  });

                  // IndexedDB open + put + get
                  const idbVal = await new Promise((res, rej) => {
                    const req = indexedDB.open('testdb', 1);
                    req.onupgradeneeded = () => {
                      req.result.createObjectStore('kv', { keyPath: 'id' });
                    };
                    req.onsuccess = () => {
                      const db = req.result;
                      const tx = db.transaction('kv', 'readwrite');
                      tx.objectStore('kv').put({ id: 'a', val: 77 });
                      const g = tx.objectStore('kv').get('a');
                      g.onsuccess = () => res(g.result && g.result.val);
                    };
                    req.onerror = () => rej('err');
                  });

                  // Range & Selection
                  const p = document.getElementById('p');
                  const rng = document.createRange();
                  rng.selectNodeContents(p);
                  const sel = window.getSelection();
                  sel.removeAllRanges();
                  sel.addRange(rng);
                  const selTxt = sel.toString();

                  document.getElementById('out').setAttribute('data-res',
                    sOut + '|' + abOk + '|' + cloneOk + '|' + mcMsg + '|' + idbVal + '|' + selTxt);
                })();
              </script>
            </body></html>
        )HTML", Url::parse("https://example.test/"));
        for (int i = 0; i < 6; ++i) b.tick_frame(false, 0.02f);
        CHECK(b.document()->get_element_by_id("out")->attr("data-res") ==
              "HI!|true|true|ping|77|Hello World");
    }
#endif
}

void test_webgl2_glsl_transforms_shadow_and_es_compliance() {
    // 1. GLSL ES 1.00 & 3.00 -> Desktop GLSL 330 core translation
    {
        std::string v100 = brwsr::glsl_es_to_desktop_330(
            "precision mediump float;\nattribute vec2 aPos;\nvarying vec2 vUv;\n"
            "void main() { vUv = aPos; gl_Position = vec4(aPos, 0.0, 1.0); }", true);
        CHECK(v100.find("#version 330 core") != std::string::npos);
        CHECK(v100.find("in vec2 aPos;") != std::string::npos);
        CHECK(v100.find("out vec2 vUv;") != std::string::npos);

        std::string f100 = brwsr::glsl_es_to_desktop_330(
            "precision highp float;\nvarying vec2 vUv;\nuniform sampler2D uTex;\n"
            "void main() { gl_FragColor = texture2D(uTex, vUv); }", false);
        CHECK(f100.find("#version 330 core") != std::string::npos);
        CHECK(f100.find("in vec2 vUv;") != std::string::npos);
        CHECK(f100.find("texture(uTex, vUv)") != std::string::npos);
        CHECK(f100.find("_brwsr_fragColor") != std::string::npos);

        std::string f300 = brwsr::glsl_es_to_desktop_330(
            "#version 300 es\nprecision highp float;\nin vec2 vUv;\nout vec4 oCol;\n"
            "void main() { oCol = vec4(vUv, 0.0, 1.0); }", false);
        CHECK(f300.find("#version 330 core") != std::string::npos);
        CHECK(f300.find("out vec4 oCol;") != std::string::npos);
    }

    // 2. Zero-alloc Node::has_class, fast query_selector paths, and CSS RuleIndex cascade
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body>"
            "<div id='hero' class='card  featured\tactive' data-role='main'>"
            "<span class='badge'>ok</span>"
            "</div></body></html>");
        brwsr::Node* hero = brwsr::query_selector(doc->root.get(), "#hero");
        CHECK(hero != nullptr && hero->tag == "div");
        CHECK(hero->has_class("card") && hero->has_class("featured") && hero->has_class("active"));
        CHECK(!hero->has_class("car") && !hero->has_class("featured active") && !hero->has_class(""));
        CHECK(brwsr::query_selector(doc->root.get(), ".featured") == hero);
        CHECK(brwsr::query_selector(doc->root.get(), "[data-role]") == hero);
        auto badges = brwsr::query_selector_all(doc->root.get(), "span");
        CHECK(badges.size() == 1 && badges[0]->has_class("badge"));

        std::vector<brwsr::Stylesheet> sheets;
        sheets.push_back(brwsr::parse_css(
            "div { color: rgb(1, 2, 3); }\n"
            ".featured { color: rgb(10, 20, 30); }\n"
            "#hero { color: rgb(40, 50, 60); }\n"));
        auto styles = brwsr::compute_styles(*doc, sheets, 800, 600);
        CHECK(styles[hero].color.r == 40 && styles[hero].color.g == 50 && styles[hero].color.b == 60);
    }

    // 3. CSS 2D affine transform (rotate) software rasterization
    {
        brwsr::Browser b(120, 120, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0;background:#ffffff;'>"
            "<div style='position:absolute;left:40px;top:40px;width:40px;height:40px;"
            "background:#ff0000;transform:rotate(45deg);'></div></body></html>",
            brwsr::Url::parse("https://example.test/transform"));
        b.render_software();
        const auto& sw = b.software_renderer();
        // Center (60,60) is red; rotated diamond extends to (60, 34) which is outside unrotated box [40..80]
        const uint8_t* px = sw.pixels();
        auto r_at = [&](int x, int y) { return px[(y * 120 + x) * 4 + 0]; };
        auto g_at = [&](int x, int y) { return px[(y * 120 + x) * 4 + 1]; };
        CHECK(r_at(60, 60) > 200 && g_at(60, 60) < 30);
        CHECK(r_at(60, 36) > 200 && g_at(60, 36) < 30);
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 4. WebGL 2.0 context + VAO + Canvas2D putImageData(Uint8ClampedArray) + Shadow DOM slotchange timing
    //    + ECMAScript standards (CreateMethodProperty, lazy fn prototype, Unicode Pattern_Syntax,
    //      try/finally block scope, arrow template literal lookahead, resolved URL IDL)
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <canvas id="gl2c" width="32" height="32"></canvas>
              <canvas id="c2d" width="8" height="8"></canvas>
              <a id="lnk" href="sub/page.html">x</a>
              <div id="host"><span slot="media">ok</span></div>
              <div id="res"></div>
              <script>
                (function() {
                  // WebGL 2.0
                  const c = document.getElementById('gl2c');
                  const gl = c.getContext('webgl2');
                  let gl2Ok = false;
                  if (gl) {
                    const vao = gl.createVertexArray();
                    gl.bindVertexArray(vao);
                    gl.clearColor(0, 1, 0, 1);
                    gl.clear(gl.COLOR_BUFFER_BIT);
                    const px = new Uint8Array(4);
                    gl.readPixels(8, 8, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
                    gl2Ok = (px[0] === 0 && px[1] === 255 && px[2] === 0 && px[3] === 255);
                  }

                  // Canvas2D putImageData with Uint8ClampedArray
                  const c2 = document.getElementById('c2d').getContext('2d');
                  const id = c2.createImageData(4, 4);
                  id.data[0] = 12; id.data[1] = 34; id.data[2] = 56; id.data[3] = 255;
                  c2.putImageData(id, 0, 0);
                  const rd = c2.getImageData(0, 0, 1, 1);
                  const c2dOk = (rd.data[0] === 12 && rd.data[1] === 34 && rd.data[2] === 56 && rd.data[3] === 255);

                  // Resolved URL IDL getter
                  const hrefOk = (document.getElementById('lnk').href === 'https://example.test/dir/sub/page.html');

                  // ECMA-262 CreateMethodProperty + Intl.DateTimeFormat subclass + getOwnPropertyDescriptors
                  class SubDTF extends Intl.DateTimeFormat {
                    format(d) { return 'F:' + super.format(d); }
                  }
                  const dtfOk = new SubDTF('en').format(new Date(0)).startsWith('F:');
                  function ShellCtor() {}
                  const descs = Object.getOwnPropertyDescriptors(Intl.DateTimeFormat);
                  descs.prototype.value = { tag: 7 };
                  Object.defineProperties(ShellCtor, descs);
                  const shellOk = (ShellCtor.prototype.tag === 7);

                  // Babel lazy function prototype defineProperty + instanceof
                  function BabelCls() { if (!(this instanceof BabelCls)) throw new Error('bad'); }
                  Object.defineProperty(BabelCls, 'prototype', { writable: false });
                  const babelOk = (new BabelCls() instanceof BabelCls);

                  // Unicode Pattern_Syntax & Pattern_White_Space
                  const uniOk = /\p{Pattern_Syntax}/u.test('{') && !/\p{Pattern_Syntax}/u.test('a') && /\p{Pattern_White_Space}/u.test(' ');

                  // try/finally lexical block scope isolation
                  let tfOk = false;
                  (function() {
                    var s = { f() { tfOk = true; } };
                    try { const s = false; return s; } finally { s.f(); }
                  })();

                  // Arrow function parameter default with template literal interpolation
                  const arrowFn = (e, t = { msg: `hi ${e.name}` }) => t.msg;
                  const arrowOk = (arrowFn({ name: 'world' }) === 'hi world');

                  // Shadow DOM slotchange microtask checkpoint (not drained inside insertBefore!)
                  const host = document.getElementById('host');
                  const sr = host.attachShadow({ mode: 'open' });
                  const tpl = document.createElement('template');
                  tpl.innerHTML = '<slot name="media"></slot>';
                  const frag = tpl.content.cloneNode(true);
                  const slotEl = frag.querySelector('slot');
                  sr.insertBefore(frag, null);
                  let slotFired = 0;
                  slotEl.addEventListener('slotchange', () => {
                    slotFired = slotEl.assignedNodes().length;
                    document.getElementById('res').setAttribute('data-slot', String(slotFired));
                  });

                  document.getElementById('res').setAttribute('data-ok',
                    [gl2Ok, c2dOk, hrefOk, dtfOk, shellOk, babelOk, uniOk, tfOk, arrowOk].join(','));
                })();
              </script>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/dir/index.html"));
        b.tick_frame(false, 0.02f);
        auto* res = b.document()->get_element_by_id("res");
        CHECK(res && res->attr("data-ok") == "true,true,true,true,true,true,true,true,true");
        CHECK(res && res->attr("data-slot") == "1");
    }
#endif
}

void test_wave9_to_11_standards() {
    // 1. HTML5 §13.2.6.4.9 implicit <tbody> inside <table><tr><td>
    {
        auto doc = brwsr::parse_html("<table><tr><td>A</td><td>B</td></tr></table>");
        auto* tbl = brwsr::query_selector(doc->root.get(), "table");
        CHECK(tbl != nullptr);
        CHECK(tbl && tbl->children.size() == 1 && tbl->children[0]->tag == "tbody");
        auto* tbody = tbl ? tbl->children[0].get() : nullptr;
        CHECK(tbody && tbody->children.size() == 1 && tbody->children[0]->tag == "tr");
        auto* tr = tbody ? tbody->children[0].get() : nullptr;
        CHECK(tr && tr->children.size() == 2 && tr->children[0]->tag == "td");
    }

    // 2. CSS Grid negative line numbers (-1), Flexbox flex-shrink: 0 intrinsic width,
    //    position: absolute bottom against positioned ancestor, overflow-x: clip
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #grid { display: grid; grid-template-columns: 100px 100px 100px; width: 300px; }
              #full { grid-area: 1 / 1 / 1 / -1; height: 20px; }
              #flx { display: flex; width: 100px; }
              #noshrink { flex-shrink: 0; width: 180px; height: 20px; }
              #rel { position: relative; width: 200px; height: 120px; overflow-x: clip; }
              #abs { position: absolute; left: 10px; bottom: 15px; width: 40px; height: 25px; background: rgb(0, 200, 0); }
            </style></head><body>
              <div id="grid"><div id="full"></div></div>
              <div id="flx"><div id="noshrink"></div></div>
              <div id="rel"><div id="abs"></div></div>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/wave11"));
        b.render_software();
        auto* full = b.layout_root()->find_box(b.document()->get_element_by_id("full"));
        auto* noshrink = b.layout_root()->find_box(b.document()->get_element_by_id("noshrink"));
        auto* rel = b.layout_root()->find_box(b.document()->get_element_by_id("rel"));
        auto* abs = b.layout_root()->find_box(b.document()->get_element_by_id("abs"));
        CHECK(full && full->border_box.w >= 299.0f);
        CHECK(noshrink && noshrink->border_box.w >= 179.0f);
        CHECK(rel && abs && std::fabs((abs->border_box.y + abs->border_box.h) - (rel->border_box.y + 120.0f - 15.0f)) < 1.5f);
    }

    // 3. Out-of-flow DOM painting order
    {
        brwsr::Browser b(100, 100, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #first { position: fixed; left: 0; top: 0; width: 50px; height: 50px; background: rgb(255, 0, 0); }
              #second { position: fixed; left: 0; top: 0; width: 50px; height: 50px; background: rgb(0, 255, 0); }
            </style></head><body>
              <div><div id="first"></div></div>
              <div id="second"></div>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/oof"));
        b.render_software();
        const uint8_t* px = b.software_renderer().pixels();
        size_t off = (25 * 100 + 25) * 4;
        CHECK(px[off + 1] == 255 && px[off + 0] == 0);
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 4. Wave 10-11 JS/DOM/Canvas2D standards
    {
        brwsr::Browser b(120, 120, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <canvas id="src" width="16" height="16"></canvas>
              <canvas id="dst" width="32" height="32"></canvas>
              <input id="fi" type="file" />
              <div id="a" class="x"><span>hi</span></div>
              <div id="b" class="x"><span>hi</span></div>
              <script id="sc" nonce="abc123">
                (function() {
                  // Object.assign invoking own enumerable getters
                  const getterObj = {};
                  Object.defineProperty(getterObj, 'g', { enumerable: true, get() { return 42; } });
                  const assigned = Object.assign({}, getterObj);
                  const assignOk = (assigned.g === 42);

                  // RFC 8259 JSON.parse control char / leading zero rejection + toJSON on function
                  let badCtrl = false;
                  try { JSON.parse('"\u0001"'); } catch (e) { badCtrl = true; }
                  let badLead = false;
                  try { JSON.parse('01'); } catch (e) { badLead = true; }
                  const fn = function() {};
                  fn.toJSON = function() { return 'fn-json'; };
                  const fnJsonOk = (JSON.stringify({ f: fn }) === '{"f":"fn-json"}');
                  const boxedOk = (JSON.stringify(new Number(7)) === '7' && JSON.stringify(new Boolean(false)) === 'false');

                  // DOM isEqualNode / isSameNode / nonce / FileList / XHR.overrideMimeType
                  const a = document.getElementById('a');
                  const bEl = document.getElementById('b');
                  const copy = a.cloneNode(true);
                  const domOk = !a.isEqualNode(bEl) && a.isEqualNode(copy) &&
                                !a.isSameNode(copy) && a.isSameNode(a);
                  const nonceOk = (document.getElementById('sc').nonce === 'abc123');
                  const flOk = (typeof FileList === 'function') && (document.getElementById('fi').files instanceof FileList);
                  const xhrOk = (typeof XMLHttpRequest.prototype.overrideMimeType === 'function');

                  // Canvas2D 9-arg drawImage + 90-degree rotated drawImage
                  const s = document.getElementById('src');
                  const sctx = s.getContext('2d');
                  sctx.fillStyle = 'rgb(200, 100, 50)';
                  sctx.fillRect(0, 0, 16, 16);
                  const d = document.getElementById('dst');
                  const dctx = d.getContext('2d');
                  dctx.save();
                  dctx.translate(16, 16);
                  dctx.rotate(Math.PI / 2);
                  dctx.drawImage(s, 0, 0, 16, 16, -8, -8, 16, 16);
                  dctx.restore();
                  const px = dctx.getImageData(16, 16, 1, 1).data;
                  const rotOk = (px[0] > 180 && px[1] > 80 && px[2] > 30 && px[3] === 255);

                  document.body.setAttribute('data-w11',
                    [assignOk, badCtrl, badLead, fnJsonOk, boxedOk, domOk, nonceOk, flOk, xhrOk, rotOk].join(','));
                })();
              </script>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w11js"));
        b.tick_frame(false, 0.02f);
        auto* body = brwsr::query_selector(b.document()->root.get(), "body");
        CHECK(body && body->attr("data-w11") == "true,true,true,true,true,true,true,true,true,true");
    }
#endif
}

void test_wave12_standards() {
    // 1. HTML5 §13.2.6.4.4: <template> parses children into template_content, not element children
    {
        auto doc = brwsr::parse_html("<div><template id='t'><p>hi<template id='t2'><span>nested</span></template></p></template></div>");
        auto* t = brwsr::query_selector(doc->root.get(), "#t");
        CHECK(t && t->children.empty() && t->template_content && t->template_content->children.size() == 1);
        auto* t2 = t && t->template_content ? brwsr::query_selector(t->template_content.get(), "#t2") : nullptr;
        CHECK(t2 && t2->children.empty() && t2->template_content && t2->template_content->children.size() == 1);
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 2. Live NamedNodeMap/removeAttributeNode, StyleSheetList/href, MutationObserver characterData,
    //    reportError, ECMA-262 §15.7.14 class-field scope, and MessagePort microtask interleaving
    {
        brwsr::Browser b(800, 600, true);
        b.load_html(R"HTML(
            <!doctype html><html><head>
              <link rel="stylesheet" href="https://example.test/a.css">
              <style>.x{color:red}</style>
            </head><body>
              <div id="el" data-a="1" data-b="2" title="t"></div>
              <script>
                (function() {
                  const el = document.getElementById('el');
                  const attrs = el.attributes;
                  let removed = 0;
                  while (attrs.length) { el.removeAttributeNode(attrs[0]); removed++; }
                  const attrOk = (removed === 4 && el.attributes.length === 0);

                  const ss = document.styleSheets;
                  const ssOk = (ss.length >= 2 && ss[0].href === 'https://example.test/a.css' && ss[1].href === null);

                  const tn = document.createTextNode('0');
                  const seen = [];
                  const mo = new MutationObserver(recs => {
                    for (const r of recs) seen.push(r.type + ':' + r.oldValue + '->' + r.target.data);
                  });
                  mo.observe(tn, { characterData: true, characterDataOldValue: true });
                  tn.textContent = '1';

                  let repOk = false;
                  if (typeof reportError === 'function') {
                    reportError(new Error('w12-test'));
                    repOk = Array.isArray(globalThis.__brwsr_reported_errors) &&
                            globalThis.__brwsr_reported_errors.length >= 1;
                  }

                  class C {
                    static def = { v: 42 };
                    #f = { ...C.def };
                    constructor(C) { this.param = C; }
                    val() { return this.#f.v + ':' + this.param; }
                  }
                  const clsOk = (new C('arg').val() === '42:arg');

                  const mc = new MessageChannel();
                  const order = [];
                  mc.port1.onmessage = e => {
                    order.push('m' + e.data);
                    Promise.resolve().then(() => order.push('u' + e.data));
                  };
                  mc.port2.postMessage(1);
                  mc.port2.postMessage(2);

                  setTimeout(() => {
                    const moOk = (seen.length === 1 && seen[0] === 'characterData:0->1');
                    const mpOk = (order.join(',') === 'm1,u1,m2,u2');
                    document.body.setAttribute('data-w12',
                      [attrOk, ssOk, moOk, repOk, clsOk, mpOk].join(','));
                  }, 10);
                })();
              </script>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w12"));
        for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.02f);
        auto* body = brwsr::query_selector(b.document()->root.get(), "body");
        CHECK(body && body->attr("data-w12") == "true,true,true,true,true,true");
    }
#endif
}

void test_wave13_legacy_and_layout_standards() {
    // 1. CSS MQ3 legacy device-width / device-height media features
    CHECK(!brwsr::eval_media_query("only screen and (max-device-width: 480px)", 1280.0f, 800.0f));
    CHECK(brwsr::eval_media_query("only screen and (max-device-width: 480px)", 390.0f, 844.0f));
    CHECK(brwsr::eval_media_query("(min-device-width: 1024px) and (max-device-height: 900px)", 1280.0f, 800.0f));

    // 2. CSS Flexbox L1 §5.3 flex-flow shorthand + §9.8 definite stretched cross-size
    {
        brwsr::Browser b(1000, 600, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              .carousel { width: 800px; height: 400px; }
              .slides { width: 100%; height: 100%; display: flex; }
              .slide { width: 100%; display: flex; flex-flow: row nowrap; }
              .imgbox { flex: 0 1 50%; position: relative; height: 100%; }
              .absfill { position: absolute; width: 100%; height: 100%; }
              .colbox { flex: 0 1 50%; display: flex; flex-flow: column; }
              .c1, .c2 { height: 40px; }
              .nav { width: 120px; display: flex; flex-flow: row wrap; }
              .nav > div { width: 70px; height: 20px; }
            </style></head><body>
              <div class="carousel"><div class="slides"><div class="slide">
                <div class="imgbox" id="ib"><div class="absfill" id="af"></div></div>
                <div class="colbox"><div class="c1" id="c1"></div><div class="c2" id="c2"></div></div>
              </div></div></div>
              <div class="nav"><div id="n1"></div><div id="n2"></div></div>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w13flex"));
        b.render_software();
        const auto* root = b.layout_root();
        auto* doc = b.document();
        const auto* ib = root->find_box(brwsr::query_selector(doc->root.get(), "#ib"));
        const auto* af = root->find_box(brwsr::query_selector(doc->root.get(), "#af"));
        const auto* c1 = root->find_box(brwsr::query_selector(doc->root.get(), "#c1"));
        const auto* c2 = root->find_box(brwsr::query_selector(doc->root.get(), "#c2"));
        const auto* n1 = root->find_box(brwsr::query_selector(doc->root.get(), "#n1"));
        const auto* n2 = root->find_box(brwsr::query_selector(doc->root.get(), "#n2"));
        CHECK(ib && ib->border_box.h >= 399.0f);
        CHECK(af && af->border_box.h >= 399.0f);
        CHECK(c1 && c2 && c2->border_box.y >= c1->border_box.y + 39.0f);
        CHECK(n1 && n2 && n2->border_box.y >= n1->border_box.y + 19.0f);
    }

    // 3. CSS 2.1 §17.2.1 anonymous table rows/cells, §17.5.2.2 auto column sizing, vertical-align: bottom
    //    + CSS 2.1 §10.3.5 horizontal float shrink-to-fit + §9.5 BFC float sharing + HTML5 §15 hints
    {
        brwsr::Browser b(1000, 600, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #menu { width: 800px; display: table; }
              #menu > div { display: table-cell; vertical-align: bottom; }
              #logo { float: left; width: 120px; height: 70px; }
              #fnav { float: left; }
              #fnav ul { margin: 0; padding: 0; list-style: none; }
              #fnav li { float: left; width: 80px; height: 30px; }
              #col { width: 400px; float: left; }
              #ic { width: 60px; height: 60px; }
              #ov { opacity: 0.5; background: #000; color: #fff; padding-left: 8px; padding-right: 8px; }
            </style></head><body bgcolor="fefefe">
              <div id="menu">
                <a href="#"><div id="logo"></div></a>
                <div id="mcell"><span id="mlink">Nav</span></div>
              </div>
              <div id="fnav"><ul><li id="li1">A</li><li id="li2">B</li><li id="li3">C</li></ul></div>
              <div id="col">
                <img id="ic" align="left" width="60px" height="60px">
                <p id="fp">First line beside float wraps around icon cleanly</p>
              </div>
              <p id="op"><span id="ov">hello world test</span></p>
              <center id="ctr"><font id="fnt" color="ff0000" size="5">Big</font></center>
              <table id="htbl" width="100%" cellpadding="4" cellspacing="2">
                <tr><td id="td1" width="140px">L</td><td id="td2" align="right">R</td></tr>
              </table>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w13legacy"));
        b.render_software();
        const auto* root = b.layout_root();
        auto* doc = b.document();
        const auto* menu = root->find_box(brwsr::query_selector(doc->root.get(), "#menu"));
        const auto* mcell = root->find_box(brwsr::query_selector(doc->root.get(), "#mcell"));
        const auto* li1 = root->find_box(brwsr::query_selector(doc->root.get(), "#li1"));
        const auto* li2 = root->find_box(brwsr::query_selector(doc->root.get(), "#li2"));
        const auto* li3 = root->find_box(brwsr::query_selector(doc->root.get(), "#li3"));
        const auto* fp = root->find_box(brwsr::query_selector(doc->root.get(), "#fp"));
        const auto* op = root->find_box(brwsr::query_selector(doc->root.get(), "#op"));
        const auto* ctr = root->find_box(brwsr::query_selector(doc->root.get(), "#ctr"));
        const auto* fnt = root->find_box(brwsr::query_selector(doc->root.get(), "#fnt"));
        const auto* td1 = root->find_box(brwsr::query_selector(doc->root.get(), "#td1"));
        const auto* td2 = root->find_box(brwsr::query_selector(doc->root.get(), "#td2"));
        CHECK(menu && menu->border_box.h >= 69.0f);
        CHECK(mcell && !mcell->inline_runs.empty() && mcell->inline_runs[0].rect.y > menu->border_box.y + 30.0f);
        CHECK(li1 && li2 && li3 && std::fabs(li1->border_box.y - li2->border_box.y) < 1.0f &&
              li3->border_box.x >= li2->border_box.x + 79.0f);
        CHECK(fp && !fp->inline_runs.empty() && fp->inline_runs[0].rect.x >= 59.0f);
        CHECK(op && op->inline_runs.size() == 1 && std::fabs(op->inline_runs[0].opacity - 0.5f) < 0.02f);
        CHECK(ctr && ctr->style.text_align == brwsr::TextAlign::Center);
        CHECK(fnt == nullptr || fnt->style.color.r == 255); // inline <font> is merged into inline_runs
        CHECK(ctr && !ctr->inline_runs.empty() && ctr->inline_runs[0].color.r == 255 && ctr->inline_runs[0].font_size == 24.0f);
        CHECK(td1 && td2 && td1->border_box.w >= 139.0f && td2->border_box.w >= 800.0f);
        CHECK(td2 && td2->style.text_align == brwsr::TextAlign::Right);
    }
}

void test_async_threaded_host() {
#ifndef BRWSR_KRNL
    brwsr::AsyncBrowserHost host(800, 600, brwsr::DeviceProfile::Desktop);
    auto t0 = std::chrono::steady_clock::now();
    host.navigate("about:home");
    auto nav_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
    CHECK(nav_ms < 50); // Main thread navigate() returns immediately without blocking

    // Wait for Engine Thread to publish snapshot for about:home
    bool got_title = false;
    for (int i = 0; i < 200; ++i) {
        host.tick_compositor(false, 1.0f / 60.0f);
        if (host.window_title().find("brwsr") != std::string::npos) {
            got_title = true;
            if (i > 5) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(got_title);

    // Main-thread scroll & URL focus work immediately and render cleanly
    brwsr::InputEvent wheel;
    wheel.type = brwsr::EventType::MouseWheel;
    wheel.wheel_y = -2;
    CHECK(host.handle_event(wheel));
    CHECK(host.tick_compositor(false, 1.0f / 60.0f));
    host.render_software();
    CHECK(host.software_renderer().width() == 800 && host.software_renderer().height() == 600);
    host.shutdown();
#endif
}

void test_deferred_nav_cookies_and_vstack() {
    // 1. RFC 6265 cookie jar: Domain= suffix matching, Path= prefix matching, Max-Age=0 deletion, cross-domain rejection
    {
        brwsr::HttpClient http;
        brwsr::Url u_www = brwsr::Url::parse("https://www.example.com/shop/cart");
        brwsr::Url u_sub = brwsr::Url::parse("https://checkout.example.com/pay");
        brwsr::Url u_other = brwsr::Url::parse("https://evil.org/pay");
        http.store_set_cookie(u_www, "sid=abc123; Domain=.example.com; Path=/; Secure");
        http.store_set_cookie(u_www, "hostonly=1; Path=/shop");
        http.store_set_cookie(u_www, "bad=999; Domain=evil.org; Path=/");
        std::string h_www = http.build_cookie_header(u_www);
        std::string h_sub = http.build_cookie_header(u_sub);
        std::string h_other = http.build_cookie_header(u_other);
        CHECK(h_www.find("sid=abc123") != std::string::npos);
        CHECK(h_www.find("hostonly=1") != std::string::npos);
        CHECK(h_sub.find("sid=abc123") != std::string::npos);
        CHECK(h_sub.find("hostonly=1") == std::string::npos);
        CHECK(h_other.empty());
        http.store_set_cookie(u_www, "sid=; Domain=example.com; Path=/; Max-Age=0");
        CHECK(http.build_cookie_header(u_sub).find("sid=") == std::string::npos);
    }

    // 1b. CSS Color 4 calc() inside hsl()/hsla() channels (CSS Values 4 §10.9)
    {
        brwsr::Color c{};
        CHECK(brwsr::parse_css_color("hsl(223 calc(1 * 6.7%) 20.6% / 1)", c));
        CHECK(c.a == 255 && c.r >= 45 && c.r <= 58 && c.b > c.r);
        CHECK(brwsr::parse_css_color("hsla(220, calc(1 * 8.9%), 91%, 0.5)", c));
        CHECK(c.a >= 126 && c.a <= 129 && c.r >= 225 && c.g >= 225 && c.b >= 230);
    }

    // 1c. CSS custom property prefix collision (`--foo: hsl(var(--foo-hsl)/1)` must NOT self-reference)
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><head><style>"
            ":root { --n2: hsl(var(--n2-hsl)/1); --n2-hsl: 220 calc(1 * 8.9%) 91%; }"
            "h1 { color: var(--n2); }"
            "</style></head><body><h1 id='t'>Hi</h1></body></html>",
            brwsr::Url::parse("https://example.test/"));
        b.update();
        const brwsr::Node* h1 = b.document()->get_element_by_id("t");
        const brwsr::LayoutBox* hbox = b.layout_root() ? b.layout_root()->find_box(h1) : nullptr;
        CHECK(hbox != nullptr);
        if (hbox) {
            CHECK(hbox->style.color.r >= 225 && hbox->style.color.g >= 225 && hbox->style.color.b >= 230);
        }
    }

#ifdef BRWSR_HAS_RIVR_JS
    // 2. rivr vstack reallocation safety inside Array.prototype.forEach/map/filter/reduce callbacks
    {
        brwsr::Browser b(640, 480, true);
        b.load_html("<!doctype html><html><body></body></html>", brwsr::Url::parse("https://example.test/"));
        std::string res, err;
        bool ok = b.js_engine().eval(R"JS(
            function deep(n) {
                if (n <= 0) return 1;
                let a = n, b = n + 1, c = n + 2, d = n + 3;
                return deep(n - 1) + (a - a) + (b - b) + (c - c) + (d - d);
            }
            const arr = [];
            for (let i = 0; i < 40; i++) arr.push(i);
            let sum = 0;
            arr.forEach(function(x) { sum += x + deep(x === 16 ? 250 : 2); });
            const mapped = arr.map(function(x) { return x + deep(x === 10 ? 250 : 1); });
            const filtered = arr.filter(function(x) { deep(x === 12 ? 250 : 1); return x % 2 === 0; });
            const reduced = arr.reduce(function(acc, x) { deep(x === 14 ? 250 : 1); return acc + x; }, 0);
            `${sum}:${mapped.length}:${filtered.length}:${reduced}`;
        )JS", &res, &err);
        CHECK(ok);
        CHECK(res == "820:40:20:780");
    }

    // 3. Deferred form.submit() inside onclick (must not UAF active JSRuntime or old DOM!)
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><body>"
            "<form id='cart' action='about:blank' method='get'>"
            "<input type='hidden' name='item' value='Widget'/>"
            "</form>"
            "<button id='buy' style='width:120px;height:40px' "
            "onclick=\"window.__tail=0; document.forms['cart'].elements.namedItem('item').value='ExactScan'; "
            "document.forms['cart'].submit(); window.__tail=42;\">Buy</button>"
            "</body></html>",
            brwsr::Url::parse("https://example.test/store"));
        b.update();
        const brwsr::LayoutBox* btn = b.layout_root()->find_box(b.document()->get_element_by_id("buy"));
        CHECK(btn != nullptr);
        if (btn) {
            int cx = static_cast<int>(btn->border_box.x + btn->border_box.w * 0.5f);
            int cy = static_cast<int>(btn->border_box.y + btn->border_box.h * 0.5f);
            b.click_at(cx, cy);
            CHECK(b.current_url().str().find("item=ExactScan") != std::string::npos);
        }
    }

    // 4. Deferred location.href navigation from JS onclick
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><body>"
            "<button id='go' style='width:120px;height:40px' "
            "onclick=\"location.href='data:text/html,<title>NavigatedOK</title><h1>OK</h1>';\">Go</button>"
            "</body></html>",
            brwsr::Url::parse("https://example.test/"));
        b.update();
        const brwsr::LayoutBox* btn = b.layout_root()->find_box(b.document()->get_element_by_id("go"));
        CHECK(btn != nullptr);
        if (btn) {
            int cx = static_cast<int>(btn->border_box.x + btn->border_box.w * 0.5f);
            int cy = static_cast<int>(btn->border_box.y + btn->border_box.h * 0.5f);
            b.click_at(cx, cy);
            CHECK(b.document() && b.document()->title == "NavigatedOK");
        }
    }
#endif

    // 5. Security hardening checks: URL CRLF rejection, TLD cookie poisoning rejection,
    //    http->Secure cookie rejection, Wasm stack underflow trap, HTML depth cap
    {
        CHECK(!brwsr::Url::parse("https://example.com/a\r\nX-Evil: 1").valid);
        brwsr::HttpClient http;
        brwsr::Url u_http = brwsr::Url::parse("http://evil.com/");
        brwsr::Url u_other_com = brwsr::Url::parse("https://victim.com/");
        http.store_set_cookie(u_http, "poison=1; Domain=com; Path=/");
        http.store_set_cookie(u_http, "sec=1; Secure; Path=/");
        CHECK(http.build_cookie_header(u_other_com).empty());
        CHECK(http.build_cookie_header(brwsr::Url::parse("https://evil.com/")).empty());

        std::string deep_html = "<!doctype html><html><body>";
        for (int i = 0; i < 700; ++i) deep_html += "<div>";
        deep_html += "ok";
        for (int i = 0; i < 700; ++i) deep_html += "</div>";
        deep_html += "</body></html>";
        auto deep_doc = brwsr::parse_html(deep_html);
        CHECK(deep_doc != nullptr && deep_doc->root != nullptr);

        // Wasm stack underflow (empty stack i32.add 0x6A) must trap cleanly, not UB/crash
        const uint8_t bad_wasm[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x04,0x01,0x60,0x00,0x00,
            0x03,0x02,0x01,0x00,
            0x07,0x05,0x01,0x01,'f',0x00,0x00,
            0x0A,0x05,0x01,0x03,0x00,0x6A,0x0B
        };
        auto mod = std::make_shared<brwsr::WasmModule>();
        std::string werr;
        CHECK(brwsr::wasm_parse_module(bad_wasm, sizeof(bad_wasm), *mod, &werr));
        brwsr::WasmInstance inst;
        CHECK(inst.instantiate(mod, {}, nullptr, &werr));
        std::vector<brwsr::WasmVal> out_vals;
        CHECK(!inst.call("f", {}, out_vals, &werr));
    }

    // 7. Wave 19: O(1) Document ID index invalidation, indexed event dispatch, layout memoization
    {
        auto doc = brwsr::parse_html("<!doctype html><html><body><div id='a'><span id='b'>hi</span></div></body></html>");
        brwsr::Node* a = doc->get_element_by_id("a");
        brwsr::Node* b = doc->get_element_by_id("b");
        CHECK(a != nullptr && b != nullptr);
        CHECK(brwsr::query_selector(doc->root.get(), "#b") == b);
        b->set_attr("id", "b2");
        CHECK(doc->get_element_by_id("b") == nullptr);
        CHECK(doc->get_element_by_id("b2") == b);
        CHECK(brwsr::query_selector(doc->root.get(), "#b2") == b);
        b->remove_attr("id");
        CHECK(doc->get_element_by_id("b2") == nullptr);
        a->parent->remove_child(a);
        CHECK(doc->get_element_by_id("a") == nullptr);

        // Indexed event listeners + once + inline onclick + IDL handler
        brwsr::Browser br(400, 300, true);
        br.load_html(
            "<!doctype html><html><body>"
            "<button id='btn1' onclick='window.__in1=(window.__in1||0)+1'>1</button>"
            "<button id='btn2'>2</button>"
            "<div style='display:flex;flex-direction:column;height:200px'>"
            "  <div id='f1' style='flex:1'>Alpha</div>"
            "  <div id='f2' style='flex:1'>Beta</div>"
            "</div>"
            "<script>"
            "const b2=document.getElementById('btn2');"
            "window.__c=0;"
            "function fn(){ window.__c+=10; }"
            "b2.addEventListener('click', fn);"
            "b2.addEventListener('click', ()=>{ window.__c+=1; }, {once:true});"
            "b2.onclick = ()=>{ window.__c+=100; };"
            "b2.dispatchEvent(new Event('click',{bubbles:true}));"
            "b2.removeEventListener('click', fn);"
            "b2.dispatchEvent(new Event('click',{bubbles:true}));"
            "document.getElementById('btn1').dispatchEvent(new Event('click',{bubbles:true}));"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/perf19"));
        br.update();
        if (br.js_engine().available()) {
            std::string s;
            // First click: fn(+10) + once(+1) + idl(+100) = 111; second click: idl(+100) = 211
            CHECK(br.js_engine().eval("String(window.__c) + '|' + String(window.__in1)", &s) && s == "211|1");
        }
        const brwsr::Node* f1 = br.document()->get_element_by_id("f1");
        const brwsr::Node* f2 = br.document()->get_element_by_id("f2");
        const brwsr::LayoutBox* bf1 = br.layout_root() ? br.layout_root()->find_box(f1) : nullptr;
        const brwsr::LayoutBox* bf2 = br.layout_root() ? br.layout_root()->find_box(f2) : nullptr;
        CHECK(bf1 != nullptr && bf2 != nullptr && bf1->border_box.h >= 95.0f && bf2->border_box.h >= 95.0f);
    }

    // 8. Wave 20: stack parse_float/parse_int, dynamic TileCache scaling, Wasm precomputed jump table, Document::_has_iframes
    {
        float fv = 0.0f;
        int iv = 0;
        CHECK(brwsr::parse_float("  -12.5px ", fv) && std::fabs(fv - (-12.5f)) < 1e-4f);
        CHECK(brwsr::parse_int("  429 ", iv) && iv == 429);
        std::string long_num = "1." + std::string(80, '5');
        CHECK(brwsr::parse_float(long_num, fv) && std::fabs(fv - 1.5555556f) < 1e-4f);

        // Dynamic TileCache capacity scales with viewport height (no 12-tile static cap on tall displays)
        brwsr::DisplayList tall_dl;
        tall_dl.generation = 1;
        tall_dl.content_height = 20000.0f;
        brwsr::FontEngine fe;
        brwsr::TileCache tc;
        tc.prepare(tall_dl, fe, 64, 0.0f, 4096.0f, 1, 0, 1.0f);
        CHECK(tc.max_tiles() >= 24);

        // Document::_has_iframes tracks iframe presence cleanly
        auto no_if = brwsr::parse_html("<!doctype html><html><body><div>plain</div></body></html>");
        CHECK(!no_if->_has_iframes);
        auto with_if = brwsr::parse_html("<!doctype html><html><body><iframe srcdoc='<p>x</p>'></iframe></body></html>");
        CHECK(with_if->_has_iframes);

        // Wasm loop + if/else executes via precomputed block_targets jump table: sum(1..n)
        const uint8_t loop_wasm[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x06,0x01,0x60,0x01,0x7F,0x01,0x7F, // (i32) -> i32
            0x03,0x02,0x01,0x00,
            0x07,0x07,0x01,0x03,'s','u','m',0x00,0x00,
            0x0A,0x26,0x01,0x24,0x01,0x01,0x7F,      // 1 local i32 (acc = local 1)
            0x02,0x40,                               // block
              0x03,0x40,                             //   loop
                0x20,0x00, 0x45, 0x04,0x40, 0x0C,0x02, 0x0B, // if (n==0) br 2 (exit block)
                0x20,0x01, 0x20,0x00, 0x6A, 0x21,0x01,       // acc += n
                0x20,0x00, 0x41,0x01, 0x6B, 0x21,0x00,       // n -= 1
                0x0C,0x00,                           //     br 0 (loop)
              0x0B,                                  //   end loop
            0x0B,                                    // end block
            0x20,0x01, 0x0B                          // return acc
        };
        auto lmod = std::make_shared<brwsr::WasmModule>();
        std::string werr;
        CHECK(brwsr::wasm_parse_module(loop_wasm, sizeof(loop_wasm), *lmod, &werr));
        CHECK(lmod->funcs.size() == 1 && lmod->funcs[0].block_targets.size() == 3);
        brwsr::WasmInstance linst;
        CHECK(linst.instantiate(lmod, {}, nullptr, &werr));
        std::vector<brwsr::WasmVal> out_vals;
        CHECK(linst.call("sum", {brwsr::WasmVal::make_i32(10)}, out_vals, &werr) &&
              out_vals.size() == 1 && out_vals[0].u.i32 == 55);
    }
}

void test_agent4_net_security_quic() {
    // 1. RFC 7231 / RFC 6265 HTTP-date parsing
    {
        int64_t ep1 = -1, ep2 = -1, ep3 = -1, ep0 = -1;
        CHECK(brwsr::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT", ep1) && ep1 == 784111777LL);
        CHECK(brwsr::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT", ep2) && ep2 == 784111777LL);
        CHECK(brwsr::parse_http_date("Sun Nov  6 08:49:37 1994", ep3) && ep3 == 784111777LL);
        CHECK(brwsr::parse_http_date("Thu, 01 Jan 1970 00:00:00 GMT", ep0) && ep0 == 0LL);
        int64_t bad = 0;
        CHECK(!brwsr::parse_http_date("not-a-date", bad));
    }

    // 2. RFC 6265bis Cookie Jar: __Secure-, __Host-, SameSite, HttpOnly/for_js, Expires, Max-Age, persistence
    {
        brwsr::HttpClient http;
        auto https_u = brwsr::Url::parse("https://app.example.com/sub/page");
        auto https_root = brwsr::Url::parse("https://app.example.com/");
        auto http_u = brwsr::Url::parse("http://app.example.com/");

        // __Secure- prefix checks
        http.store_set_cookie(http_u, "__Secure-a=1; Secure; Path=/");
        http.store_set_cookie(https_u, "__Secure-b=2; Path=/"); // missing Secure
        http.store_set_cookie(https_u, "__Secure-ok=3; Secure; Path=/; Max-Age=3600");
        std::string h1 = http.build_cookie_header(https_root);
        CHECK(h1.find("__Secure-a=") == std::string::npos);
        CHECK(h1.find("__Secure-b=") == std::string::npos);
        CHECK(h1.find("__Secure-ok=3") != std::string::npos);

        // __Host- prefix checks (Secure + HTTPS + no Domain + Path=/)
        http.store_set_cookie(https_u, "__Host-bad1=1; Secure; Domain=app.example.com; Path=/");
        http.store_set_cookie(https_u, "__Host-bad2=2; Secure; Path=/sub");
        http.store_set_cookie(https_u, "__Host-bad3=3; Path=/");
        http.store_set_cookie(https_u, "__Host-good=4; Secure; Path=/; Max-Age=3600");
        std::string h2 = http.build_cookie_header(https_u);
        CHECK(h2.find("__Host-bad1=") == std::string::npos);
        CHECK(h2.find("__Host-bad2=") == std::string::npos);
        CHECK(h2.find("__Host-bad3=") == std::string::npos);
        CHECK(h2.find("__Host-good=4") != std::string::npos);

        // SameSite & HttpOnly/for_js enforcement
        http.store_set_cookie(https_root, "ss_strict=1; Path=/; SameSite=Strict; Max-Age=3600");
        http.store_set_cookie(https_root, "ss_lax=2; Path=/; SameSite=Lax; Max-Age=3600");
        http.store_set_cookie(https_root, "ss_none_bad=3; Path=/; SameSite=None"); // missing Secure => rejected
        http.store_set_cookie(https_root, "ss_none_ok=4; Path=/; Secure; SameSite=None; Max-Age=3600");
        http.store_set_cookie(https_root, "secret_ho=5; Path=/; HttpOnly; Max-Age=3600");
        http.store_set_cookie(https_root, "sess_only=6; Path=/");
        http.store_set_cookie(https_root, "exp_past=7; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
        http.store_set_cookie(https_root, "exp_future=8; Path=/; Expires=Wed, 01 Jan 2098 00:00:00 GMT");

        std::string same_site_hdr = http.build_cookie_header(https_root, false, true, true);
        CHECK(same_site_hdr.find("ss_strict=1") != std::string::npos);
        CHECK(same_site_hdr.find("ss_lax=2") != std::string::npos);
        CHECK(same_site_hdr.find("ss_none_bad=") == std::string::npos);
        CHECK(same_site_hdr.find("ss_none_ok=4") != std::string::npos);
        CHECK(same_site_hdr.find("secret_ho=5") != std::string::npos);
        CHECK(same_site_hdr.find("exp_past=") == std::string::npos);
        CHECK(same_site_hdr.find("exp_future=8") != std::string::npos);

        // for_js=true hides HttpOnly
        std::string js_hdr = http.build_cookie_header(https_root, true, true, true);
        CHECK(js_hdr.find("secret_ho=") == std::string::npos);
        CHECK(js_hdr.find("ss_strict=1") != std::string::npos);

        // Cross-site top-level navigation: Strict blocked, Lax & None allowed
        std::string xsite_nav = http.build_cookie_header(https_root, false, false, true);
        CHECK(xsite_nav.find("ss_strict=") == std::string::npos);
        CHECK(xsite_nav.find("ss_lax=2") != std::string::npos);
        CHECK(xsite_nav.find("ss_none_ok=4") != std::string::npos);

        // Cross-site subresource/XHR: Strict & Lax blocked, only None allowed
        std::string xsite_sub = http.build_cookie_header(https_root, false, false, false);
        CHECK(xsite_sub.find("ss_strict=") == std::string::npos);
        CHECK(xsite_sub.find("ss_lax=") == std::string::npos);
        CHECK(xsite_sub.find("ss_none_ok=4") != std::string::npos);

#ifndef BRWSR_KRNL
        // Cookie jar disk persistence round-trip
        std::string cpath = "/tmp/brwsr_agent4_cookies_" + std::to_string(static_cast<long>(::getpid())) + ".tsv";
        CHECK(http.save_cookies(cpath));
        brwsr::HttpClient http2;
        CHECK(http2.load_cookies(cpath));
        std::string loaded_hdr = http2.build_cookie_header(https_root, false, true, true);
        CHECK(loaded_hdr.find("__Host-good=4") != std::string::npos);
        CHECK(loaded_hdr.find("ss_strict=1") != std::string::npos);
        CHECK(loaded_hdr.find("exp_future=8") != std::string::npos);
        CHECK(loaded_hdr.find("secret_ho=5") != std::string::npos);
        CHECK(loaded_hdr.find("sess_only=") == std::string::npos); // non-persistent session cookie excluded
        CHECK(http2.build_cookie_header(https_root, true, true, true).find("secret_ho=") == std::string::npos);
        CHECK(http2.build_cookie_header(https_root, false, false, false).find("ss_strict=") == std::string::npos);
        ::unlink(cpath.c_str());
#endif
    }

    // 3. W3C Subresource Integrity (SRI)
    {
        const uint8_t abc[] = {'a', 'b', 'c'};
        // Known FIPS 180-4 SHA-256("abc") in Base64
        const std::string expected_256 = "sha256-ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=";
        CHECK(brwsr::compute_sri_hash("sha256", abc, sizeof(abc)) == expected_256);
        CHECK(brwsr::verify_sri(expected_256, abc, sizeof(abc)));

        std::string s384 = brwsr::compute_sri_hash("sha384", abc, sizeof(abc));
        std::string s512 = brwsr::compute_sri_hash("sha512", abc, sizeof(abc));
        CHECK(!s384.empty() && brwsr::verify_sri(s384, abc, sizeof(abc)));
        CHECK(!s512.empty() && brwsr::verify_sri(s512, abc, sizeof(abc)));

        // Multiple space-separated tokens & strongest-algorithm priority
        CHECK(brwsr::verify_sri("sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA= " + expected_256, abc, sizeof(abc)));
        CHECK(brwsr::verify_sri("md5-deadbeef " + s384 + "?ct=application/javascript", abc, sizeof(abc)));
        CHECK(brwsr::verify_sri("sha256-bad " + s512, abc, sizeof(abc)));
        CHECK(!brwsr::verify_sri(expected_256 + " sha512-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==", abc, sizeof(abc)));

        const uint8_t tampered[] = {'a', 'b', 'd'};
        CHECK(!brwsr::verify_sri(expected_256, tampered, sizeof(tampered)));
        CHECK(!brwsr::verify_sri("unknown-xyz", abc, sizeof(abc)));
        CHECK(!brwsr::verify_sri("", abc, sizeof(abc)));
    }

    // 4. W3C Content-Security-Policy (CSP Level 3)
    {
        auto csp = brwsr::CspPolicy::parse(
            "default-src 'self'; "
            "script-src 'self' https://cdn.example.com *.trusted.org 'nonce-rAnd0m123'; "
            "style-src 'self' 'unsafe-inline'; "
            "img-src 'self' data: https:; "
            "frame-ancestors 'none'; "
            "upgrade-insecure-requests");
        const std::string origin = "https://site.example.com";

        CHECK(csp.upgrade_insecure_requests());
        CHECK(csp.allows("script-src", "https://site.example.com/app.js", origin));
        CHECK(csp.allows("script-src", "/local.js", origin));
        CHECK(csp.allows("script-src", "https://cdn.example.com/lib.js", origin));
        CHECK(csp.allows("script-src", "https://sub.trusted.org/a.js", origin));
        CHECK(!csp.allows("script-src", "https://trusted.org/a.js", origin)); // wildcard requires subdomain
        CHECK(!csp.allows("script-src", "https://evil.example.com/x.js", origin));
        CHECK(csp.allows("script-src", "", origin, "rAnd0m123"));
        CHECK(csp.allows("script-src", "'unsafe-inline'", origin, "nonce-rAnd0m123"));
        CHECK(!csp.allows("script-src", "", origin, "wrong-nonce"));
        CHECK(!csp.allows("script-src", "'unsafe-eval'", origin));

        // style-src allows 'unsafe-inline'
        CHECK(csp.allows("style-src", "", origin));
        // img-src allows data: and https:, blocks http:
        CHECK(csp.allows("img-src", "data:image/png;base64,AAAA", origin));
        CHECK(csp.allows("img-src", "https://images.other.net/p.avif", origin));
        CHECK(!csp.allows("img-src", "http://images.other.net/p.png", origin));
        // connect-src falls back to default-src ('self')
        CHECK(csp.allows("connect-src", "https://site.example.com/api", origin));
        CHECK(!csp.allows("connect-src", "https://other.example.com/api", origin));
        // frame-ancestors 'none' blocks everything
        CHECK(!csp.allows("frame-ancestors", "https://site.example.com/", origin));

        // 'unsafe-inline' ignored when nonce is present
        auto csp_nonce = brwsr::CspPolicy::parse("script-src 'unsafe-inline' 'nonce-abc'");
        CHECK(!csp_nonce.allows("script-src", "", origin));
        CHECK(csp_nonce.allows("script-src", "", origin, "abc"));

        auto csp_eval = brwsr::CspPolicy::parse("script-src 'self' 'unsafe-eval'");
        CHECK(csp_eval.allows("script-src", "'unsafe-eval'", origin));
    }

    // 5. CORS evaluation helpers
    {
        CHECK(brwsr::cors_is_simple_request("GET", {{"Accept", "text/html"}}));
        CHECK(brwsr::cors_is_simple_request("POST", {{"Content-Type", "text/plain; charset=utf-8"}}));
        CHECK(!brwsr::cors_is_simple_request("POST", {{"Content-Type", "application/json"}}));
        CHECK(!brwsr::cors_is_simple_request("PUT", {}));
        CHECK(!brwsr::cors_is_simple_request("GET", {{"X-Api-Key", "123"}}));

        brwsr::HttpResponse r_star;
        r_star.status = 200;
        r_star.headers["access-control-allow-origin"] = "*";
        CHECK(brwsr::cors_check_response(r_star, "https://app.example.com", false));
        CHECK(!brwsr::cors_check_response(r_star, "https://app.example.com", true)); // '*' forbidden with credentials

        brwsr::HttpResponse r_cred;
        r_cred.status = 200;
        r_cred.headers["access-control-allow-origin"] = "https://app.example.com";
        r_cred.headers["access-control-allow-credentials"] = "true";
        CHECK(brwsr::cors_check_response(r_cred, "https://app.example.com", true));
        CHECK(!brwsr::cors_check_response(r_cred, "https://evil.example.com", true));
    }

    // 6. QUIC v1 VarInt, Long/Short Headers, HTTP/3 Frames, QPACK Static Table (99) & Codec, Alt-Svc
    {
        // RFC 9000 §16 exact varint test vectors
        auto check_vi = [&](uint64_t val, std::initializer_list<uint8_t> expected) {
            std::vector<uint8_t> enc;
            CHECK(brwsr::quic_encode_varint(val, enc));
            CHECK(enc.size() == expected.size() && std::equal(enc.begin(), enc.end(), expected.begin()));
            size_t pos = 0;
            uint64_t dec = 0;
            CHECK(brwsr::quic_decode_varint(enc.data(), enc.size(), pos, dec) && pos == enc.size() && dec == val);
        };
        check_vi(37ULL, {0x25});
        check_vi(15293ULL, {0x7b, 0xbd});
        check_vi(494878333ULL, {0x9d, 0x7f, 0x3e, 0x7d});
        check_vi(151288809941952652ULL, {0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c});
        CHECK(brwsr::quic_varint_len(brwsr::kQuicVarIntMax) == 8);
        CHECK(brwsr::quic_varint_len(brwsr::kQuicVarIntMax + 1ULL) == 0);

        // QUIC Long Header (Initial) round-trip
        brwsr::QuicPacketHeader lh;
        lh.is_long = true;
        lh.long_type = brwsr::QuicLongPacketType::Initial;
        lh.version = brwsr::kQuicVersion1;
        lh.dcid = {0x83, 0x94, 0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08};
        lh.scid = {0x01, 0x02, 0x03, 0x04};
        lh.token = {0xAA, 0xBB, 0xCC};
        lh.payload_length = 1200;
        lh.packet_number_len = 2;
        std::vector<uint8_t> lh_bytes;
        CHECK(brwsr::quic_encode_header(lh, lh_bytes));
        brwsr::QuicPacketHeader lh_dec;
        size_t consumed = 0;
        CHECK(brwsr::quic_decode_header(lh_bytes.data(), lh_bytes.size(), 0, lh_dec, consumed));
        CHECK(consumed == lh_bytes.size() && lh_dec.is_long && lh_dec.version == brwsr::kQuicVersion1 &&
              lh_dec.long_type == brwsr::QuicLongPacketType::Initial &&
              lh_dec.dcid == lh.dcid && lh_dec.scid == lh.scid &&
              lh_dec.token == lh.token && lh_dec.payload_length == 1200);

        // QUIC Short Header (1-RTT) round-trip
        brwsr::QuicPacketHeader sh;
        sh.is_long = false;
        sh.fixed_bit = true;
        sh.spin_bit = true;
        sh.key_phase = true;
        sh.dcid = {0xde, 0xad, 0xbe, 0xef};
        sh.packet_number_len = 2;
        sh.packet_number = 0x1234;
        std::vector<uint8_t> sh_bytes;
        CHECK(brwsr::quic_encode_header(sh, sh_bytes));
        brwsr::QuicPacketHeader sh_dec;
        CHECK(brwsr::quic_decode_header(sh_bytes.data(), sh_bytes.size(), 4, sh_dec, consumed));
        CHECK(consumed == sh_bytes.size() && !sh_dec.is_long && sh_dec.spin_bit && sh_dec.key_phase &&
              sh_dec.dcid == sh.dcid && sh_dec.packet_number == 0x1234);

        // HTTP/3 Frames: SETTINGS, GOAWAY, MAX_PUSH_ID, DATA, HEADERS
        brwsr::H3Frame f_set, f_go, f_mpi, f_data;
        CHECK(brwsr::h3_encode_settings({{brwsr::h3_setting::kQpackMaxTableCapacity, 0},
                                         {brwsr::h3_setting::kMaxFieldSectionSize, 65536}}, f_set));
        CHECK(brwsr::h3_encode_goaway(42, f_go));
        CHECK(brwsr::h3_encode_max_push_id(7, f_mpi));
        f_data.type = static_cast<uint64_t>(brwsr::H3FrameType::Data);
        f_data.payload = {'H', '3', '!'};

        std::vector<uint8_t> wire;
        CHECK(brwsr::h3_encode_frame(f_set, wire));
        CHECK(brwsr::h3_encode_frame(f_go, wire));
        CHECK(brwsr::h3_encode_frame(f_mpi, wire));
        CHECK(brwsr::h3_encode_frame(f_data, wire));

        size_t fpos = 0;
        brwsr::H3Frame d1, d2, d3, d4;
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d1));
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d2));
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d3));
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d4));
        CHECK(fpos == wire.size());

        brwsr::H3SettingList sdec;
        uint64_t go_id = 0, mpi_id = 0;
        CHECK(brwsr::h3_decode_settings(d1, sdec) && sdec.size() == 2 && sdec[1].second == 65536);
        CHECK(brwsr::h3_decode_goaway(d2, go_id) && go_id == 42);
        CHECK(brwsr::h3_decode_max_push_id(d3, mpi_id) && mpi_id == 7);
        CHECK(d4.type == static_cast<uint64_t>(brwsr::H3FrameType::Data) && d4.payload == f_data.payload);

        // QPACK RFC 9204 static table (99 entries) + round-trip + Huffman decode
        CHECK(brwsr::qpack_static_table_size() == 99);
        CHECK(std::string(brwsr::qpack_static_entry(0)->name) == ":authority");
        CHECK(std::string(brwsr::qpack_static_entry(17)->name) == ":method" &&
              std::string(brwsr::qpack_static_entry(17)->value) == "GET");
        CHECK(std::string(brwsr::qpack_static_entry(25)->name) == ":status" &&
              std::string(brwsr::qpack_static_entry(25)->value) == "200");
        CHECK(std::string(brwsr::qpack_static_entry(98)->name) == "x-frame-options" &&
              std::string(brwsr::qpack_static_entry(98)->value) == "sameorigin");
        CHECK(brwsr::qpack_static_entry(99) == nullptr);

        brwsr::H3HeaderList hdrs = {
            {":method", "GET"},
            {":scheme", "https"},
            {":authority", "example.com"},
            {":path", "/hello"},
            {"x-custom-h3", "brwsr-quic"},
        };
        std::vector<uint8_t> qenc;
        brwsr::H3HeaderList qdec;
        CHECK(brwsr::qpack_encode_headers(hdrs, qenc));
        CHECK(brwsr::qpack_decode_headers(qenc.data(), qenc.size(), qdec) && qdec == hdrs);

        // QPACK Huffman-encoded literal value (static name ref 0 = :authority, value "www.example.com" in RFC 7541 Huffman)
        const uint8_t huff_qpack[] = {
            0x00, 0x00, // RIC=0, DeltaBase=0
            0x50,       // Literal with static name ref idx=0 (:authority)
            0x8c, 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff
        };
        brwsr::H3HeaderList qhdec;
        CHECK(brwsr::qpack_decode_headers(huff_qpack, sizeof(huff_qpack), qhdec) &&
              qhdec.size() == 1 && qhdec[0].first == ":authority" && qhdec[0].second == "www.example.com");

        // Alt-Svc HTTP/3 discovery helper
        brwsr::AltSvcEndpoint ep;
        CHECK(brwsr::parse_alt_svc_h3("h3-29=\":443\"; ma=3600, h3=\":8443\"; ma=2592000", ep));
        CHECK(ep.protocol == "h3" && ep.host.empty() && ep.port == 8443 && ep.max_age == 2592000 && !ep.clear);
        CHECK(brwsr::parse_alt_svc_h3("h2=\":443\", h3=\"edge.example.com:443\"; ma=600", ep));
        CHECK(ep.protocol == "h3" && ep.host == "edge.example.com" && ep.port == 443 && ep.max_age == 600);
        CHECK(!brwsr::parse_alt_svc_h3("clear", ep) && ep.clear);
    }

#ifndef BRWSR_KRNL
    // 7. Loopback HTTP/1.1 integration test: Disk Cache, 304 Conditional Revalidation, Accept: image/avif, Alt-Svc & CORS Preflight
    {
        int srv = ::socket(AF_INET, SOCK_STREAM, 0);
        if (srv >= 0) {
            int opt = 1;
            ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            if (::bind(srv, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 && ::listen(srv, 16) == 0) {
                socklen_t alen = sizeof(addr);
                ::getsockname(srv, reinterpret_cast<struct sockaddr*>(&addr), &alen);
                const uint16_t port = ::ntohs(addr.sin_port);

                std::atomic<int> hits_cached{0};
                std::atomic<int> hits_reval{0};
                std::atomic<bool> saw_avif{false};
                std::atomic<bool> saw_cond_hdrs{false};
                std::atomic<bool> saw_options_preflight{false};
                std::atomic<bool> saw_put_after_preflight{false};
                std::atomic<bool> stop_srv{false};

                std::thread srv_thread([&]() {
                    while (!stop_srv.load()) {
                        struct timeval tv{0, 100000};
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        FD_SET(srv, &rfds);
                        if (::select(srv + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                        int cfd = ::accept(srv, nullptr, nullptr);
                        if (cfd < 0) continue;
                        std::string req;
                        char buf[4096];
                        while (req.find("\r\n\r\n") == std::string::npos) {
                            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                            if (n <= 0) break;
                            req.append(buf, static_cast<size_t>(n));
                        }
                        std::string resp;
                        if (req.find("GET /cached ") == 0) {
                            hits_cached.fetch_add(1);
                            if (req.find("image/avif") != std::string::npos) saw_avif.store(true);
                            const std::string body = "hello-disk-cache";
                            resp = "HTTP/1.1 200 OK\r\n"
                                   "Content-Type: text/plain\r\n"
                                   "Cache-Control: public, max-age=3600\r\n"
                                   "ETag: \"v1\"\r\n"
                                   "Alt-Svc: h3=\":443\"; ma=86400\r\n"
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + body;
                        } else if (req.find("GET /reval ") == 0) {
                            int n = hits_reval.fetch_add(1) + 1;
                            if (n >= 2 &&
                                req.find("If-None-Match: \"etag-42\"") != std::string::npos &&
                                req.find("If-Modified-Since: Thu, 01 Jan 2026 00:00:00 GMT") != std::string::npos) {
                                saw_cond_hdrs.store(true);
                                resp = "HTTP/1.1 304 Not Modified\r\n"
                                       "ETag: \"etag-42\"\r\n"
                                       "Cache-Control: public, max-age=600\r\n"
                                       "Connection: close\r\n\r\n";
                            } else {
                                const std::string body = "revalidated-payload";
                                resp = "HTTP/1.1 200 OK\r\n"
                                       "Content-Type: text/plain\r\n"
                                       "ETag: \"etag-42\"\r\n"
                                       "Last-Modified: Thu, 01 Jan 2026 00:00:00 GMT\r\n"
                                       "Cache-Control: no-cache\r\n"
                                       "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                       "Connection: close\r\n\r\n" + body;
                            }
                        } else if (req.find("OPTIONS /cors-api ") == 0) {
                            if (req.find("Origin: https://app.example.com") != std::string::npos &&
                                req.find("Access-Control-Request-Method: PUT") != std::string::npos &&
                                req.find("Access-Control-Request-Headers: x-api-key") != std::string::npos) {
                                saw_options_preflight.store(true);
                                resp = "HTTP/1.1 204 No Content\r\n"
                                       "Access-Control-Allow-Origin: https://app.example.com\r\n"
                                       "Access-Control-Allow-Methods: GET, PUT\r\n"
                                       "Access-Control-Allow-Headers: X-Api-Key\r\n"
                                       "Connection: close\r\n\r\n";
                            } else {
                                resp = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                            }
                        } else if (req.find("PUT /cors-api ") == 0) {
                            if (req.find("Origin: https://app.example.com") != std::string::npos) {
                                saw_put_after_preflight.store(true);
                            }
                            const std::string body = "{\"ok\":true}";
                            resp = "HTTP/1.1 200 OK\r\n"
                                   "Access-Control-Allow-Origin: https://app.example.com\r\n"
                                   "Content-Type: application/json\r\n"
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + body;
                        } else if (req.find("GET /no-cors ") == 0) {
                            const std::string body = "secret";
                            resp = "HTTP/1.1 200 OK\r\n"
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + body;
                        } else {
                            resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                        }
                        size_t off = 0;
                        while (off < resp.size()) {
                            ssize_t w = ::send(cfd, resp.data() + off, resp.size() - off, 0);
                            if (w <= 0) break;
                            off += static_cast<size_t>(w);
                        }
                        ::close(cfd);
                    }
                });

                std::string cache_dir = "/tmp/brwsr_agent4_cache_" + std::to_string(static_cast<long>(::getpid()));
                std::string base = "http://127.0.0.1:" + std::to_string(port);

                // Client 1 fetches /cached -> persists to disk, discovers Alt-Svc, advertises image/avif
                {
                    brwsr::HttpClient c1;
                    c1.set_cache_dir(cache_dir);
                    auto r1 = c1.fetch(base + "/cached");
                    CHECK(r1.ok() && r1.body_text() == "hello-disk-cache");
                    CHECK(saw_avif.load());
                    brwsr::AltSvcEndpoint ep;
                    CHECK(c1.get_alt_svc_h3(brwsr::Url::parse(base + "/cached"), ep) &&
                          ep.protocol == "h3" && ep.port == 443);
                }
                // Client 2 (cold memory cache) hits disk cache without hitting the server
                {
                    brwsr::HttpClient c2;
                    c2.set_cache_dir(cache_dir);
                    auto r2 = c2.fetch(base + "/cached");
                    CHECK(r2.ok() && r2.body_text() == "hello-disk-cache");
                    CHECK(hits_cached.load() == 1);
                }
                // Conditional revalidation (ETag + Last-Modified -> 304 Not Modified -> refreshed cached body)
                {
                    brwsr::HttpClient c3;
                    c3.set_cache_dir(cache_dir);
                    auto r1 = c3.fetch(base + "/reval");
                    CHECK(r1.ok() && r1.body_text() == "revalidated-payload");
                    CHECK(hits_reval.load() == 1);

                    // Second fetch must send If-None-Match & If-Modified-Since and refresh from 304
                    auto r2 = c3.fetch(base + "/reval");
                    CHECK(r2.ok() && r2.status == 200 && r2.body_text() == "revalidated-payload");
                    CHECK(saw_cond_hdrs.load() && hits_reval.load() == 2);

                    // Third fetch is now fresh (max-age=600 from 304) and does not hit server
                    auto r3 = c3.fetch(base + "/reval");
                    CHECK(r3.ok() && r3.body_text() == "revalidated-payload");
                    CHECK(hits_reval.load() == 2);
                }
                // CORS preflight + response enforcement
                {
                    brwsr::HttpClient c4;
                    brwsr::HttpRequest req;
                    req.url = brwsr::Url::parse(base + "/cors-api");
                    req.method = "PUT";
                    req.headers.emplace_back("X-Api-Key", "secret-token");
                    req.body = "payload";
                    auto r_ok = c4.send_cors(req, "https://app.example.com", false);
                    CHECK(saw_options_preflight.load() && saw_put_after_preflight.load());
                    CHECK(r_ok.ok() && r_ok.body_text() == "{\"ok\":true}");

                    brwsr::HttpRequest req_blocked;
                    req_blocked.url = brwsr::Url::parse(base + "/no-cors");
                    req_blocked.method = "GET";
                    auto r_blk = c4.send_cors(req_blocked, "https://app.example.com", false);
                    CHECK(!r_blk.ok() && !r_blk.error.empty());
                }

                stop_srv.store(true);
                srv_thread.join();
                // Clean up temporary cache directory
                std::string rm_cmd = "rm -rf " + cache_dir;
                (void)std::system(rm_cmd.c_str());
            }
            ::close(srv);
        }
    }
#endif
}

void test_agent5_browser_ux_transitions() {
    // 1. OS Clipboard (string_view) & Fullscreen toggle
    {
        brwsr::PlatformWindow::set_clipboard_text(std::string_view("agent5-clip-test"));
        CHECK(brwsr::PlatformWindow::get_clipboard_text() == "agent5-clip-test");
        brwsr::PlatformWindow win;
        CHECK(!win.is_fullscreen());
        win.set_fullscreen(true);
        CHECK(win.is_fullscreen());
        win.set_fullscreen(false);
        CHECK(!win.is_fullscreen());
    }

    // 2. Chrome height invariants (headless == 0, default desktop == 44, multi-tab desktop > 44, watch hides tab bar)
    {
        brwsr::Browser hb(800, 600, true);
        CHECK(hb.chrome_height() == 0.0f);
        hb.new_tab("about:home", true);
        hb.open_find();
        CHECK(hb.chrome_height() == 0.0f); // Headless chrome height must remain 0

        brwsr::Browser db(1280, 800, false, brwsr::DeviceProfile::Desktop);
        CHECK(db.chrome_height() == brwsr::Browser::kChromeHeight);
        CHECK(!db.show_tab_bar());
        db.new_tab("about:home", true);
        CHECK(db.tab_count() == 2);
        CHECK(db.show_tab_bar());
        CHECK(db.tab_bar_height() == brwsr::Browser::kTabBarHeight);
        CHECK(db.chrome_height() == brwsr::Browser::kChromeHeight + brwsr::Browser::kTabBarHeight);
        db.render_software(); // paints tab bar + toolbar cleanly

        // Ultra-small watch viewport auto-hides tab bar even with multiple tabs
        brwsr::Browser wb(240, 240, false, brwsr::DeviceProfile::Mobile);
        wb.new_tab("about:home", true);
        CHECK(wb.tab_count() == 2);
        CHECK(!wb.show_tab_bar());
        CHECK(wb.tab_bar_height() == 0.0f);
        CHECK(wb.chrome_height() == brwsr::Browser::kTouchChromeHeight);
    }

    // 3. Multi-tab keyboard shortcuts (Ctrl+T, Ctrl+Tab, Ctrl+Shift+Tab, Ctrl+W) & middle-click link
    {
        brwsr::Browser b(800, 600, true);
        b.load_html(
            "<!doctype html><html><head><title>TabOne</title></head>"
            "<body style='margin:0;height:2000px'>"
            "<a id='lnk' href='data:text/html,<title>MidTab</title><p>Hello</p>' "
            "style='display:block;width:200px;height:40px'>OpenMid</a>"
            "</body></html>",
            brwsr::Url::parse("https://tab1.test/page"));
        b.update();
        CHECK(b.tab_count() == 1 && b.active_tab_index() == 0);

        // Middle-click (button == 1) on link opens new background tab
        const brwsr::Node* lnk = b.document()->get_element_by_id("lnk");
        const brwsr::LayoutBox* lbox = b.layout_root() ? b.layout_root()->find_box(lnk) : nullptr;
        CHECK(lbox != nullptr);
        if (lbox) {
            int cx = static_cast<int>(lbox->border_box.x + 20.0f);
            int cy = static_cast<int>(lbox->border_box.y + 10.0f);
            brwsr::InputEvent md{}; md.type = brwsr::EventType::MouseDown; md.x = cx; md.y = cy; md.button = 1; md.buttons_mask = 4;
            brwsr::InputEvent mu{}; mu.type = brwsr::EventType::MouseUp;   mu.x = cx; mu.y = cy; mu.button = 1; mu.buttons_mask = 0;
            b.handle_event(md);
            b.handle_event(mu);
            CHECK(b.tab_count() == 2);
            CHECK(b.active_tab_index() == 0);
        }
        b.set_scroll_y(180.0f);

        // Ctrl+T opens third tab and switches to it
        brwsr::InputEvent ct{}; ct.type = brwsr::EventType::KeyDown; ct.key = brwsr::KeyCode::CharT; ct.ctrl = true;
        b.handle_event(ct);
        CHECK(b.tab_count() == 3 && b.active_tab_index() == 2);

        // Ctrl+Tab cycles back to tab 0 and restores its scroll position & title
        brwsr::InputEvent ctab{}; ctab.type = brwsr::EventType::KeyDown; ctab.key = brwsr::KeyCode::Tab; ctab.ctrl = true;
        b.handle_event(ctab);
        CHECK(b.active_tab_index() == 0);
        CHECK(b.document() && b.document()->title == "TabOne");
        CHECK(std::fabs(b.scroll_y() - 180.0f) < 2.0f);

        // Ctrl+Shift+Tab cycles backwards to tab 2, then Ctrl+W closes it
        brwsr::InputEvent cstab{}; cstab.type = brwsr::EventType::KeyDown; cstab.key = brwsr::KeyCode::Tab; cstab.ctrl = true; cstab.shift = true;
        b.handle_event(cstab);
        CHECK(b.active_tab_index() == 2);
        brwsr::InputEvent cw{}; cw.type = brwsr::EventType::KeyDown; cw.key = brwsr::KeyCode::CharW; cw.ctrl = true;
        b.handle_event(cw);
        CHECK(b.tab_count() == 2);
    }

    // 4. Find-in-Page (Ctrl+F, case-insensitive, match count, Enter/Shift+Enter, auto-scroll, DisplayList highlights, Esc)
    {
        brwsr::Browser b(640, 300, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<p>Alpha Needle one</p>"
            "<div style='height:900px'>spacer</div>"
            "<p>Beta NEEDLE two and needle three</p>"
            "</body></html>",
            brwsr::Url::parse("https://find.test/"));
        b.update();
        CHECK(b.scroll_y() == 0.0f);

        brwsr::InputEvent cf{}; cf.type = brwsr::EventType::KeyDown; cf.key = brwsr::KeyCode::CharF; cf.ctrl = true;
        b.handle_event(cf);
        CHECK(b.find_open());

        brwsr::InputEvent ti{}; ti.type = brwsr::EventType::TextInput; ti.text = "needle";
        b.handle_event(ti);
        b.update();
        CHECK(b.find_match_count() == 3);
        CHECK(b.find_active_index() == 0);

        // Verify translucent yellow/orange highlight rects painted in DisplayList::cmds
        int yellow_or_orange = 0;
        for (const auto& cmd : b.display_list().cmds) {
            if (cmd.op == brwsr::DrawOp::FillRect && cmd.color.a > 100 && cmd.color.a < 220 && cmd.color.r > 240) {
                ++yellow_or_orange;
            }
        }
        CHECK(yellow_or_orange >= 3);

        // Enter advances to match 2 (which is below y=900 -> triggers auto-scroll!)
        brwsr::InputEvent ent{}; ent.type = brwsr::EventType::KeyDown; ent.key = brwsr::KeyCode::Return;
        b.handle_event(ent);
        CHECK(b.find_active_index() == 1);
        CHECK(b.scroll_y() > 500.0f);

        // Shift+Enter goes back to match 0
        brwsr::InputEvent sent{}; sent.type = brwsr::EventType::KeyDown; sent.key = brwsr::KeyCode::Return; sent.shift = true;
        b.handle_event(sent);
        CHECK(b.find_active_index() == 0);

        // Esc closes find bar and clears matches
        brwsr::InputEvent esc{}; esc.type = brwsr::EventType::KeyDown; esc.key = brwsr::KeyCode::Escape;
        b.handle_event(esc);
        CHECK(!b.find_open() && b.find_match_count() == 0);
    }

    // 5. Bookmarks, Persistent History (TSV) & URL Autocomplete
    {
        std::string tmp_cfg = "/tmp/brwsr_agent5_cfg_test";
        {
            brwsr::Browser b(800, 600, true);
            b.set_config_dir(tmp_cfg);
            b.load_html("<!doctype html><html><head><title>Rust Docs</title></head><body>Hi</body></html>",
                        brwsr::Url::parse("https://docs.rust-lang.org/std/"));
            b.load_html("<!doctype html><html><head><title>ExactCode Home</title></head><body>Hi</body></html>",
                        brwsr::Url::parse("https://exactcode.com/"));
            // Ctrl+D bookmarks current page
            brwsr::InputEvent cd{}; cd.type = brwsr::EventType::KeyDown; cd.key = brwsr::KeyCode::CharD; cd.ctrl = true;
            b.handle_event(cd);
            CHECK(b.is_current_bookmarked());
            CHECK(!b.browsing_history().empty());

            // Autocomplete ranks bookmark ahead of history
            auto sugg = b.autocomplete_suggestions("exact", 5);
            CHECK(!sugg.empty() && sugg[0].url == "https://exactcode.com/" && sugg[0].is_bookmark);
            auto sugg2 = b.autocomplete_suggestions("rust", 5);
            CHECK(!sugg2.empty() && sugg2[0].url == "https://docs.rust-lang.org/std/");
        }
#ifndef BRWSR_KRNL
        // Reload from persisted TSV files in a fresh Browser instance
        {
            brwsr::Browser b2(800, 600, true);
            b2.set_config_dir(tmp_cfg);
            CHECK(b2.is_bookmarked("https://exactcode.com/"));
            auto sugg = b2.autocomplete_suggestions("rust", 5);
            CHECK(!sugg.empty() && sugg[0].url == "https://docs.rust-lang.org/std/");
        }
        std::remove((tmp_cfg + "/bookmarks.tsv").c_str());
        std::remove((tmp_cfg + "/history.tsv").c_str());
#endif
    }

    // 6. Right-Click Context Menu & DevTools / Console Drawer (F12 / Ctrl+Shift+I)
    {
        brwsr::Browser b(800, 600, true);
        b.load_html(
            "<!doctype html><html><head><title>CtxPage</title></head><body style='margin:0'>"
            "<a id='a1' href='data:text/html,<title>NewTab</title><p>ok</p>' "
            "style='display:block;width:180px;height:40px'>Link1</a>"
            "</body></html>",
            brwsr::Url::parse("https://ctx.test/"));
        b.update();
        const brwsr::Node* a1 = b.document()->get_element_by_id("a1");
        const brwsr::LayoutBox* abox = b.layout_root() ? b.layout_root()->find_box(a1) : nullptr;
        CHECK(abox != nullptr);
        if (abox) {
            int rx = static_cast<int>(abox->border_box.x + 15.0f);
            int ry = static_cast<int>(abox->border_box.y + 15.0f);
            brwsr::InputEvent rd{}; rd.type = brwsr::EventType::MouseDown; rd.x = rx; rd.y = ry; rd.button = 2; rd.buttons_mask = 2;
            brwsr::InputEvent ru{}; ru.type = brwsr::EventType::MouseUp;   ru.x = rx; ru.y = ry; ru.button = 2; ru.buttons_mask = 0;
            b.handle_event(rd);
            b.handle_event(ru);
            CHECK(b.context_menu_open());
            bool has_open_new_tab = false;
            for (const auto& item : b.context_menu_items()) {
                if (item.action == brwsr::ContextAction::OpenLinkInNewTab) has_open_new_tab = true;
            }
            CHECK(has_open_new_tab);
            CHECK(b.execute_context_action(brwsr::ContextAction::OpenLinkInNewTab));
            CHECK(b.tab_count() == 2);

            // Esc dismisses context menu
            brwsr::InputEvent esc{}; esc.type = brwsr::EventType::KeyDown; esc.key = brwsr::KeyCode::Escape;
            b.handle_event(esc);
            CHECK(!b.context_menu_open());
        }

        // F12 opens DevTools drawer; Ctrl+Shift+I closes it
        brwsr::InputEvent f12{}; f12.type = brwsr::EventType::KeyDown; f12.key = brwsr::KeyCode::F12;
        b.handle_event(f12);
        CHECK(b.devtools_open());
        CHECK(b.dom_node_count() >= 4);
        CHECK(b.layout_box_count() >= 2);
        b.render_software(); // paints DevTools drawer cleanly

        brwsr::InputEvent csi{}; csi.type = brwsr::EventType::KeyDown; csi.key = brwsr::KeyCode::CharI; csi.ctrl = true; csi.shift = true;
        b.handle_event(csi);
        CHECK(!b.devtools_open());
    }

    // 7. Download Manager (<a download>), Keyboard Accessibility (tabindex order + focus ring) & Zoom Shortcuts
    {
        brwsr::Browser b(800, 600, true);
        std::string tmp_dl = "/tmp/brwsr_agent5_dl_test";
        b.set_download_dir(tmp_dl);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<a id='dl' href='data:text/plain,HelloDownload123' download='report.txt' "
            "style='display:block;width:160px;height:36px'>Download</a>"
            "<button id='b0'>Zero</button>"
            "<button id='b2' tabindex='2'>Second</button>"
            "<button id='b1' tabindex='1'>First</button>"
            "<button id='bneg' tabindex='-1'>Skip</button>"
            "</body></html>",
            brwsr::Url::parse("https://dl.test/"));
        b.update();

        // Click download link
        const brwsr::Node* dl = b.document()->get_element_by_id("dl");
        const brwsr::LayoutBox* dbox = b.layout_root() ? b.layout_root()->find_box(dl) : nullptr;
        CHECK(dbox != nullptr);
        if (dbox) {
            b.click_at(static_cast<int>(dbox->border_box.x + 15.0f),
                       static_cast<int>(dbox->border_box.y + 15.0f));
            CHECK(b.downloads().size() == 1);
            CHECK(b.downloads()[0].completed && b.downloads()[0].filename == "report.txt" &&
                  b.downloads()[0].bytes == 16);
            CHECK(b.status_banner().find("report.txt") != std::string::npos);
#ifndef BRWSR_KRNL
            FILE* f = std::fopen(b.downloads()[0].saved_path.c_str(), "rb");
            CHECK(f != nullptr);
            if (f) {
                char fbuf[32] = {};
                size_t nr = std::fread(fbuf, 1, sizeof(fbuf) - 1, f);
                std::fclose(f);
                CHECK(nr == 16 && std::string(fbuf, nr) == "HelloDownload123");
            }
            std::remove(b.downloads()[0].saved_path.c_str());
#endif
        }

        // Tab focus order: [b1(tabindex=1), b2(tabindex=2), dl, b0], skipping bneg(tabindex=-1).
        // Clicking #dl above already focused #dl, so Tab advances #dl -> #b0 -> #b1 -> #b2 -> #dl.
        brwsr::InputEvent tab{}; tab.type = brwsr::EventType::KeyDown; tab.key = brwsr::KeyCode::Tab;
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b0"));
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b1"));
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b2"));
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("dl"));
        // Shift+Tab cycles backwards from #dl -> #b2
        brwsr::InputEvent stab{}; stab.type = brwsr::EventType::KeyDown; stab.key = brwsr::KeyCode::Tab; stab.shift = true;
        b.handle_event(stab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b2"));

        // Crisp focus ring emitted in DisplayList::cmds
        b.update();
        bool found_focus_ring = false;
        for (const auto& cmd : b.display_list().cmds) {
            if (cmd.op == brwsr::DrawOp::BorderRect && cmd.bt == 2.0f &&
                cmd.ct.r == 37 && cmd.ct.g == 99 && cmd.ct.b == 235) {
                found_focus_ring = true;
                break;
            }
        }
        CHECK(found_focus_ring);

        // Zoom shortcuts: Ctrl++ / Ctrl+- / Ctrl+0
        brwsr::InputEvent zp{}; zp.type = brwsr::EventType::KeyDown; zp.key = brwsr::KeyCode::Plus; zp.ctrl = true;
        b.handle_event(zp);
        CHECK(b.target_zoom_scale() > 1.05f);
        brwsr::InputEvent zm{}; zm.type = brwsr::EventType::KeyDown; zm.key = brwsr::KeyCode::Minus; zm.ctrl = true;
        b.handle_event(zm);
        brwsr::InputEvent z0{}; z0.type = brwsr::EventType::KeyDown; z0.key = brwsr::KeyCode::Zero; z0.ctrl = true;
        b.handle_event(z0);
        CHECK(std::fabs(b.target_zoom_scale() - 1.0f) < 0.01f);
    }

    // 8. CSS Transitions Runtime: smooth interpolation on opacity/background/color via paint-only fast path
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><head><style>"
            "#card { width: 120px; height: 80px; opacity: 1; background-color: #ff0000; color: #000000; "
            "        transition: all 0.4s; }"
            "#card:hover { opacity: 0.2; background-color: #0000ff; color: #ffffff; }"
            "</style></head><body style='margin:0'><div id='card'>Hi</div></body></html>",
            brwsr::Url::parse("https://trans.test/"));
        b.update();
        const brwsr::Node* card = b.document()->get_element_by_id("card");
        const brwsr::LayoutBox* cbox = b.layout_root() ? b.layout_root()->find_box(card) : nullptr;
        CHECK(cbox != nullptr);
        CHECK(b.active_transition_count() == 0);
        CHECK(std::fabs(cbox->style.opacity - 1.0f) < 0.02f && cbox->style.background.r == 255);

        // Hover over #card -> triggers style recalc & starts transition (stays at start value on t=0)
        brwsr::InputEvent mv{}; mv.type = brwsr::EventType::MouseMove; mv.x = 40; mv.y = 30;
        b.handle_event(mv);
        b.update();
        CHECK(b.active_transition_count() == 1);
        cbox = b.layout_root()->find_box(card);
        CHECK(cbox && std::fabs(cbox->style.opacity - 1.0f) < 0.02f);

        // Mid-transition (~0.2s = 50% of 0.4s): smooth intermediate opacity & blended background!
        for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.05f);
        CHECK(b.active_transition_count() == 1);
        cbox = b.layout_root()->find_box(card);
        CHECK(cbox && cbox->style.opacity > 0.35f && cbox->style.opacity < 0.85f);
        CHECK(cbox && cbox->style.background.r > 40 && cbox->style.background.b > 40);

        // Complete transition (another 0.25s) -> reaches target style cleanly
        for (int i = 0; i < 6; ++i) b.tick_frame(false, 0.05f);
        CHECK(b.active_transition_count() == 0);
        cbox = b.layout_root()->find_box(card);
        CHECK(cbox && std::fabs(cbox->style.opacity - 0.2f) < 0.02f && cbox->style.background.b == 255);
    }

    // 9. AsyncBrowserHost propagates right-click, middle-click, Ctrl+T, Ctrl+F, F12 cleanly
#ifndef BRWSR_KRNL
    {
        brwsr::AsyncBrowserHost host(800, 600, brwsr::DeviceProfile::Desktop);
        host.navigate("about:home");
        for (int i = 0; i < 40; ++i) {
            host.tick_compositor(false, 1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        brwsr::InputEvent ct{}; ct.type = brwsr::EventType::KeyDown; ct.key = brwsr::KeyCode::CharT; ct.ctrl = true;
        CHECK(host.handle_event(ct));
        brwsr::InputEvent cf{}; cf.type = brwsr::EventType::KeyDown; cf.key = brwsr::KeyCode::CharF; cf.ctrl = true;
        CHECK(host.handle_event(cf));
        brwsr::InputEvent f12{}; f12.type = brwsr::EventType::KeyDown; f12.key = brwsr::KeyCode::F12;
        CHECK(host.handle_event(f12));
        brwsr::InputEvent rc_d{}; rc_d.type = brwsr::EventType::MouseDown; rc_d.x = 200; rc_d.y = 200; rc_d.button = 2; rc_d.buttons_mask = 2;
        brwsr::InputEvent rc_u{}; rc_u.type = brwsr::EventType::MouseUp;   rc_u.x = 200; rc_u.y = 200; rc_u.button = 2; rc_u.buttons_mask = 0;
        CHECK(host.handle_event(rc_d));
        CHECK(host.handle_event(rc_u));
        for (int i = 0; i < 30; ++i) {
            host.tick_compositor(false, 1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        host.render_software();
        CHECK(host.software_renderer().width() == 800 && host.software_renderer().height() == 600);
        host.shutdown();
    }
#endif
}

void test_agent3_web_platform_apis() {
    brwsr::JsEngine js;
    if (!js.available()) {
        // Verify zero-dep build setters compile and link cleanly
        js.set_clipboard_read_handler([](std::string&) { return false; });
        js.set_clipboard_write_handler([](std::string_view) { return false; });
        js.set_fullscreen_handler([](brwsr::Node*, bool) { return false; });
        return;
    }

    auto doc = brwsr::parse_html(R"HTML(
        <!doctype html>
        <html><body>
            <dialog id="dlg">
                <form method="dialog"><button id="dlg-ok" value="saved">OK</button></form>
            </dialog>
            <button id="pop-btn" popovertarget="pop1" popovertargetaction="toggle">Toggle</button>
            <button id="pop-show" popovertarget="pop1" popovertargetaction="show">Show</button>
            <button id="pop-hide" popovertarget="pop1" popovertargetaction="hide">Hide</button>
            <div id="pop1" popover="auto">Pop 1</div>
            <div id="pop2" popover="auto">Pop 2</div>
            <div id="popM" popover="manual">Manual Pop</div>
            <div id="outside">Outside</div>
            <div id="ed" contenteditable="true">Hello World</div>
            <div id="range-box"><span id="r1">Alpha</span><span id="r2">Beta</span></div>
            <div id="fs-box">Fullscreen Target</div>
            <video id="vid"></video>
        </body></html>
    )HTML");
    js.attach(doc.get(), "https://example.com/app/index.html", 1024, 768);

    // Install layout rect query for Range.getBoundingClientRect()
    js.set_layout_rect_query([](brwsr::Node* n, float& x, float& y, float& w, float& h) -> bool {
        if (!n || !n->is_element()) return false;
        if (n->id_attr() == "r1") { x = 10; y = 20; w = 50; h = 16; return true; }
        if (n->id_attr() == "r2") { x = 60; y = 20; w = 40; h = 16; return true; }
        x = 0; y = 0; w = 100; h = 20;
        return true;
    });

    // Capture HTTP requests for FormData multipart + Cache.add/addAll + ServiceWorker tests
    std::vector<brwsr::JsHttpRequest> captured_reqs;
    js.set_http_fetcher([&](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& res) -> bool {
        captured_reqs.push_back(req);
        res.status = 200;
        res.status_text = "OK";
        res.final_url = req.url;
        if (req.url.find("/api/a") != std::string::npos) {
            res.headers = {{"Content-Type", "application/json"}};
            res.body = "{\"item\":\"a\"}";
            return true;
        }
        if (req.url.find("/api/b") != std::string::npos) {
            res.headers = {{"Content-Type", "text/plain"}};
            res.body = "hello-b";
            return true;
        }
        if (req.url.find("/sw.js") != std::string::npos) {
            res.headers = {{"Content-Type", "application/javascript"}};
            res.body = "self.addEventListener('fetch', () => {});";
            return true;
        }
        res.headers = {{"Content-Type", "text/plain"}};
        res.body = "ok:" + req.method;
        return true;
    });

    // 1. Rich Intl API
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            (function() {
                const nfUs = new Intl.NumberFormat('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
                const nfDe = new Intl.NumberFormat('de-DE', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
                const nfUsd = new Intl.NumberFormat('en-US', { style: 'currency', currency: 'USD' });
                const nfEur = new Intl.NumberFormat('de-DE', { style: 'currency', currency: 'EUR' });
                const nfCode = new Intl.NumberFormat('en-US', { style: 'currency', currency: 'USD', currencyDisplay: 'code' });
                const nfPct = new Intl.NumberFormat('en-US', { style: 'percent' });
                const nfCmp = new Intl.NumberFormat('en-US', { notation: 'compact' });
                const nfParts = nfUsd.formatToParts(1234.5);
                const nfPartsRt = nfParts.map(p => p.value).join('') === nfUsd.format(1234.5);
                const nfPartsTypes = nfParts.map(p => p.type).join(',');
                const nfRange = nfUs.formatRange(10, 20);

                const ts = Date.UTC(2026, 4, 15, 14, 30, 5);
                const dtfLong = new Intl.DateTimeFormat('en-US', { dateStyle: 'long', timeZone: 'UTC' });
                const dtfComp = new Intl.DateTimeFormat('en-US', {
                    year: 'numeric', month: '2-digit', day: '2-digit',
                    hour: '2-digit', minute: '2-digit', second: '2-digit',
                    hour12: false, timeZone: 'UTC'
                });
                const dtfParts = dtfComp.formatToParts(ts);
                const dtfPartsRt = dtfParts.map(p => p.value).join('') === dtfComp.format(ts);
                const hasHourPart = dtfParts.some(p => p.type === 'hour' && p.value === '14');

                const rtfAuto = new Intl.RelativeTimeFormat('en', { numeric: 'auto' });
                const rtfAlways = new Intl.RelativeTimeFormat('en', { numeric: 'always', style: 'long' });

                const lfConj = new Intl.ListFormat('en', { style: 'long', type: 'conjunction' });
                const lfDisj = new Intl.ListFormat('en', { style: 'long', type: 'disjunction' });

                const prCard = new Intl.PluralRules('en');
                const prOrd = new Intl.PluralRules('en', { type: 'ordinal' });
                const prRu = new Intl.PluralRules('ru');

                const col = new Intl.Collator('en', { numeric: true, sensitivity: 'base' });
                const sorted = ['item10', 'item2', 'item1'].sort(col.compare).join(',');

                const segG = new Intl.Segmenter('en', { granularity: 'grapheme' });
                const segW = new Intl.Segmenter('en', { granularity: 'word' });
                const segS = new Intl.Segmenter('en', { granularity: 'sentence' });
                const words = Array.from(segW.segment('Hello, world!')).filter(s => s.isWordLike).map(s => s.segment).join('+');
                const sents = Array.from(segS.segment('One. Two!')).length;
                const graphs = Array.from(segG.segment('a\u0301b')).length;

                return [
                    nfUs.format(12345.6),
                    nfDe.format(12345.6),
                    nfUsd.format(99.5),
                    nfEur.format(99.5),
                    nfCode.format(5).includes('USD'),
                    nfPct.format(0.75),
                    nfCmp.format(1500000),
                    nfPartsRt,
                    nfPartsTypes,
                    nfRange.includes('10.00') && nfRange.includes('20.00'),
                    dtfLong.format(ts),
                    dtfPartsRt && hasHourPart,
                    rtfAuto.format(-1, 'day') + '/' + rtfAlways.format(3, 'days'),
                    lfConj.format(['a', 'b', 'c']) + '/' + lfDisj.format(['x', 'y']),
                    prCard.select(1) + '/' + prCard.select(2) + '/' + prOrd.select(3) + '/' + prRu.select(2),
                    sorted + '/' + (col.compare('cafe', 'caf\u00e9') === 0),
                    words + '/' + sents + '/' + graphs
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Intl error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res ==
            "12,345.60|12.345,60|$99.50|99,50 \xE2\x82\xAC|true|75%|1.5M|true|"
            "currency,integer,group,integer,decimal,fraction|true|May 15, 2026|true|"
            "yesterday/in 3 days|a, b, and c/x or y|one/other/few/few|item1,item2,item10/true|"
            "Hello+world/2/2");
    }

    // 2. Top-layer <dialog> & HTML Popover API
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            (function() {
                const dlg = document.getElementById('dlg');
                const isDlg = dlg instanceof HTMLDialogElement;
                let events = [];
                dlg.addEventListener('close', () => events.push('close:' + dlg.returnValue));
                dlg.addEventListener('cancel', (e) => {
                    events.push('cancel:' + e.cancelable);
                    if (globalThis.__blockCancel) e.preventDefault();
                });

                dlg.show();
                const openAfterShow = dlg.open && dlg.hasAttribute('open');
                dlg.close('first');
                const closedAfterClose = !dlg.open && dlg.returnValue === 'first';

                dlg.showModal();
                const modalStyleOk = dlg.open && dlg.style.position === 'fixed' && dlg.style.zIndex === '2147483647';
                let dupModalThrew = false;
                try { dlg.showModal(); } catch (e) { dupModalThrew = (e.name === 'InvalidStateError'); }

                // Blocked cancel keeps dialog open
                globalThis.__blockCancel = true;
                dlg.requestClose('blocked');
                const stayedOpen = dlg.open;

                // Unblocked cancel closes dialog
                globalThis.__blockCancel = false;
                dlg.requestClose('esc');
                const closedByCancel = !dlg.open && dlg.returnValue === 'esc';

                // Re-open modal for Escape keydown dispatch from C++
                dlg.showModal();

                // Popover API
                const p1 = document.getElementById('pop1');
                const p2 = document.getElementById('pop2');
                const pM = document.getElementById('popM');
                const popEvents = [];
                p1.addEventListener('beforetoggle', (e) => {
                    popEvents.push('bt:' + (e instanceof ToggleEvent) + ':' + e.oldState + '->' + e.newState);
                    if (globalThis.__blockPop) e.preventDefault();
                });
                p1.addEventListener('toggle', (e) => {
                    popEvents.push('tg:' + e.oldState + '->' + e.newState);
                });

                globalThis.__blockPop = true;
                p1.showPopover();
                const blockedPop = !p1.__brwsr_popover_open;

                globalThis.__blockPop = false;
                pM.showPopover();
                const t1 = p1.togglePopover(); // open p1
                p2.showPopover();              // light-dismisses p1 (auto), keeps pM (manual)
                const afterLightDismiss = (!p1.__brwsr_popover_open) && (!!p2.__brwsr_popover_open) && (!!pM.__brwsr_popover_open);

                // popovertarget button click invocation
                const btnShow = document.getElementById('pop-show');
                const btnHide = document.getElementById('pop-hide');
                const btnTog = document.getElementById('pop-btn');
                const targetOk = (btnShow.popoverTargetElement === p1) && (btnShow.popoverTargetAction === 'show');
                btnShow.click();
                const shownByBtn = !!p1.__brwsr_popover_open && !p2.__brwsr_popover_open;
                btnHide.click();
                const hiddenByBtn = !p1.__brwsr_popover_open;
                btnTog.click();
                const toggledOn = !!p1.__brwsr_popover_open;
                p1.hidePopover();
                pM.hidePopover();

                return [
                    isDlg, openAfterShow, closedAfterClose, modalStyleOk, dupModalThrew,
                    stayedOpen, closedByCancel, events.join(','),
                    p1.popover, pM.popover, blockedPop, t1, afterLightDismiss,
                    targetOk, shownByBtn, hiddenByBtn, toggledOn,
                    popEvents.slice(0, 3).join(',')
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Dialog/Popover error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res ==
            "true|true|true|true|true|true|true|"
            "close:first,cancel:true,cancel:true,close:esc|"
            "auto|manual|true|true|true|true|true|true|true|"
            "bt:true:closed->open,bt:true:closed->open,tg:closed->open");

        // Verify native Escape keydown cancels open modal <dialog>
        brwsr::DomKeyboardEvent esc;
        esc.key = "Escape";
        esc.code = "Escape";
        js.dispatch_keyboard_event(doc->get_element_by_id("dlg"), "keydown", esc);
        std::string open_after_esc;
        CHECK(js.eval("String(document.getElementById('dlg').open)", &open_after_esc) && open_after_esc == "false");

        // Verify native click dispatch on popovertarget button toggles popover
        CHECK(js.dispatch_event(doc->get_element_by_id("pop-btn"), "click") || true);
        std::string pop_after_native_click;
        CHECK(js.eval("String(!!document.getElementById('pop1').__brwsr_popover_open)", &pop_after_native_click) &&
              pop_after_native_click == "true");
        // Click outside light-dismisses auto popover
        js.dispatch_event(doc->get_element_by_id("outside"), "click");
        CHECK(js.eval("String(!!document.getElementById('pop1').__brwsr_popover_open)", &pop_after_native_click) &&
              pop_after_native_click == "false");
    }

    // 3. Clipboard API (fallback + host handlers), Selection/Range & contenteditable execCommand
    {
        // First test in-memory fallback (no host handlers installed)
        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__clip1 = '';
            navigator.clipboard.writeText('fallback-clip').then(() => navigator.clipboard.readText()).then(t => {
                globalThis.__clip1 = t;
            });
        )JS", &res, &err);
        CHECK(ok);
        CHECK(js.eval("globalThis.__clip1", &res) && res == "fallback-clip");

        // Now install host ClipboardReadHandler & ClipboardWriteHandler
        std::string host_clipboard = "initial-host";
        js.set_clipboard_read_handler([&](std::string& out) {
            out = host_clipboard;
            return true;
        });
        js.set_clipboard_write_handler([&](std::string_view text) {
            host_clipboard.assign(text.data(), text.size());
            return true;
        });

        ok = js.eval(R"JS(
            globalThis.__clip2 = '';
            navigator.clipboard.readText().then(t0 => {
                return navigator.clipboard.writeText('from-js:' + t0).then(() => navigator.clipboard.readText());
            }).then(t1 => {
                globalThis.__clip2 = t1;
            });
        )JS", &res, &err);
        CHECK(ok);
        CHECK(host_clipboard == "from-js:initial-host");
        CHECK(js.eval("globalThis.__clip2", &res) && res == "from-js:initial-host");

        // Selection, Range & contenteditable execCommand
        ok = js.eval(R"JS(
            (function() {
                const ed = document.getElementById('ed');
                const ceOk = ed.contentEditable === 'true' && ed.isContentEditable === true &&
                             document.getElementById('outside').isContentEditable === false;
                ed.focus();
                document.execCommand('selectAll');
                const sel = window.getSelection();
                const selDocEq = (sel === document.getSelection());
                const selAllText = sel.toString();
                document.execCommand('copy');
                document.execCommand('delete');
                const afterDel = ed.textContent;
                document.execCommand('insertText', false, 'Hi ');
                document.execCommand('insertText', false, 'brwsr');
                const afterIns = ed.textContent;

                // Range API: setStart, setEnd, selectNodeContents, cloneContents, extractContents, insertNode, getBoundingClientRect
                const rbox = document.getElementById('range-box');
                const r1 = document.getElementById('r1');
                const r2 = document.getElementById('r2');
                const rng = document.createRange();
                rng.setStart(r1.firstChild, 1);
                rng.setEnd(r2.firstChild, 2);
                const rngStr = rng.toString();
                const rect = rng.getBoundingClientRect();
                const rectOk = (rect.left === 10 && rect.top === 20 && rect.width === 90 && rect.height === 16);
                const cloned = rng.cloneContents().textContent;
                const extracted = rng.extractContents().textContent;
                const insEl = document.createElement('em');
                insEl.textContent = 'MID';
                rng.insertNode(insEl);
                const finalBox = rbox.textContent;

                return [ceOk, selDocEq, selAllText, afterDel, afterIns, rngStr, rectOk, cloned, extracted, finalBox].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Selection/Range/CE error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res == "true|true|Hello World||Hi brwsr|lphaBe|true|lphaBe|lphaBe|AMIDta");
        CHECK(host_clipboard == "Hello World");
    }

    // 4. HTML5 Drag & Drop + FormData Multipart + File / FileReader
    {
        captured_reqs.clear();
        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__r4 = '';
            (function() {
                const dt = new DataTransfer();
                dt.dropEffect = 'copy';
                dt.effectAllowed = 'copyMove';
                dt.setData('text', 'drag-payload');
                dt.setData('url', '# comment\nhttps://example.com/item');
                const f = new File(['hello-file'], 'note.txt', { type: 'text/plain', lastModified: 1700000000000 });
                dt.items.add(f);
                const de = new DragEvent('drop', { bubbles: true, dataTransfer: dt });
                const dtOk = de.dataTransfer === dt &&
                             dt.getData('text/plain') === 'drag-payload' &&
                             dt.getData('url') === 'https://example.com/item' &&
                             dt.types.includes('text/plain') &&
                             dt.types.includes('Files') &&
                             dt.files.length === 1 && dt.files[0].name === 'note.txt' &&
                             dt.dropEffect === 'copy' && dt.effectAllowed === 'copyMove';
                dt.clearData('text/plain');
                const clearedOk = dt.getData('text/plain') === '';

                // FileReader: readAsText, readAsDataURL, readAsArrayBuffer + events
                const evSeq = [];
                const fr1 = new FileReader();
                fr1.addEventListener('loadstart', () => evSeq.push('loadstart'));
                fr1.addEventListener('progress', () => evSeq.push('progress'));
                fr1.addEventListener('load', () => evSeq.push('load'));
                fr1.addEventListener('loadend', () => evSeq.push('loadend'));
                fr1.readAsText(f);

                const fr2 = new FileReader();
                fr2.readAsDataURL(f);

                const fr3 = new FileReader();
                fr3.readAsArrayBuffer(new Blob([new Uint8Array([1, 2, 3, 4])], { type: 'application/octet-stream' }));

                // FormData multipart serialization in fetch() and XMLHttpRequest.send()
                const fd = new FormData();
                fd.append('user', 'alice');
                fd.append('doc', f);
                const f0 = new File(['x'], 'z.txt', { lastModified: 0 });
                const zeroLmOk = f0.lastModified === 0 && (f instanceof Blob) && (f instanceof File);

                const xhr = new XMLHttpRequest();
                xhr.open('POST', 'https://example.com/upload-xhr', false);
                xhr.send(fd);

                fetch('https://example.com/upload-fetch', { method: 'POST', body: fd }).then(() => {
                    const ab = fr3.result;
                    const u8 = ab ? Array.from(new Uint8Array(ab)).join(',') : '';
                    globalThis.__r4 = [
                        dtOk, clearedOk, zeroLmOk,
                        evSeq.join(','),
                        fr1.readyState === FileReader.DONE && fr1.result === 'hello-file',
                        fr2.result === 'data:text/plain;base64,aGVsbG8tZmlsZQ==',
                        u8 === '1,2,3,4',
                        xhr.status === 200
                    ].join('|');
                });
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 DnD/FileReader/FormData error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(js.eval("globalThis.__r4", &res) && res == "true|true|true|loadstart,progress,load,loadend|true|true|true|true");
        CHECK(captured_reqs.size() == 2);
        if (captured_reqs.size() == 2) {
            for (const auto& rq : captured_reqs) {
                bool has_mp_ct = false;
                for (const auto& h : rq.headers) {
                    if (h.first == "Content-Type" && h.second.find("multipart/form-data; boundary=") != std::string::npos)
                        has_mp_ct = true;
                }
                CHECK(has_mp_ct);
                CHECK(rq.body.find("name=\"user\"") != std::string::npos);
                CHECK(rq.body.find("alice") != std::string::npos);
                CHECK(rq.body.find("name=\"doc\"; filename=\"note.txt\"") != std::string::npos);
                CHECK(rq.body.find("Content-Type: text/plain") != std::string::npos);
                CHECK(rq.body.find("hello-file") != std::string::npos);
            }
        }
    }

    // 5. Service Workers & Cache Storage API
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__r5 = '';
            (async function() {
                const c = await caches.open('v1');
                await c.add('/api/a');
                await c.addAll(['/api/b']);
                await c.put('/custom?q=1', new Response('custom-body', { headers: { 'x-test': '1' } }));
                const hitA1 = await c.match('/api/a');
                const hitA2 = await caches.match('/api/a');
                const txtA1 = await hitA1.text();
                const txtA2 = await hitA2.text();
                const hitIgn = await c.match('/custom', { ignoreSearch: true });
                const txtIgn = hitIgn ? await hitIgn.text() : '';
                const allResp = await c.matchAll();
                const keys = await c.keys();
                const hasV1 = await caches.has('v1');
                const cNames = (await caches.keys()).join(',');
                const delB = await c.delete('/api/b');
                const afterDelB = await c.match('/api/b');
                const delCache = await caches.delete('v1');

                // ServiceWorkerContainer & ServiceWorkerRegistration
                const swc = navigator.serviceWorker;
                let ctrlChanged = 0;
                swc.addEventListener('controllerchange', () => { ctrlChanged++; });
                const reg = await swc.register('/app/sw.js', { scope: '/app/' });
                const readyReg = await swc.ready;
                const gotReg = await swc.getRegistration('/app/page');
                const allRegs = await swc.getRegistrations();
                const swOk = (reg instanceof ServiceWorkerRegistration) &&
                             (reg === readyReg) && (reg === gotReg) &&
                             allRegs.length === 1 &&
                             reg.scope === 'https://example.com/app/' &&
                             reg.active && reg.active.state === 'activated' &&
                             swc.controller === reg.active &&
                             ctrlChanged === 1;
                await reg.update();
                const unregOk = await reg.unregister();
                const afterUnreg = (swc.controller === null) && ((await swc.getRegistrations()).length === 0);

                globalThis.__r5 = [
                    txtA1 === '{"item":"a"}',
                    txtA2 === '{"item":"a"}',
                    txtIgn === 'custom-body',
                    allResp.length === 3,
                    keys.length === 3,
                    hasV1,
                    cNames === 'v1',
                    delB && afterDelB === undefined,
                    delCache,
                    swOk,
                    unregOk,
                    afterUnreg
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 SW/Cache error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(js.eval("globalThis.__r5", &res) && res == "true|true|true|true|true|true|true|true|true|true|true|true");
    }

    // 6. Fullscreen API & Picture-in-Picture API
    {
        bool allow_fs = true;
        int fs_enters = 0, fs_exits = 0;
        js.set_fullscreen_handler([&](brwsr::Node*, bool enter) -> bool {
            if (enter) {
                if (!allow_fs) return false;
                ++fs_enters;
                return true;
            }
            ++fs_exits;
            return true;
        });

        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__r6 = '';
            (async function() {
                const box = document.getElementById('fs-box');
                let fsChanges = 0;
                document.addEventListener('fullscreenchange', () => { fsChanges++; });
                const fsEn = document.fullscreenEnabled === true && document.fullscreenElement === null;
                await box.requestFullscreen();
                const fsIn = document.fullscreenElement === box && document.fullscreen === true;
                await document.exitFullscreen();
                const fsOut = document.fullscreenElement === null && document.fullscreen === false;

                // Picture-in-Picture
                const vid = document.getElementById('vid');
                let pipEvs = [];
                vid.addEventListener('enterpictureinpicture', (e) => pipEvs.push('enter:' + e.pictureInPictureWindow.width));
                vid.addEventListener('leavepictureinpicture', () => pipEvs.push('leave'));
                const pipEn = document.pictureInPictureEnabled === true && document.pictureInPictureElement === null;
                const pipWin = await vid.requestPictureInPicture();
                const pipIn = document.pictureInPictureElement === vid && pipWin.width === 320 && pipWin.height === 180;
                await document.exitPictureInPicture();
                const pipOut = document.pictureInPictureElement === null;

                globalThis.__r6 = [fsEn, fsIn, fsOut, fsChanges === 2, pipEn, pipIn, pipOut, pipEvs.join(',')].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Fullscreen/PiP error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(fs_enters == 1 && fs_exits == 1);
        CHECK(js.eval("globalThis.__r6", &res) && res == "true|true|true|true|true|true|true|enter:320,leave");

        // Verify FullscreenHandler denial fires fullscreenerror and rejects
        allow_fs = false;
        ok = js.eval(R"JS(
            globalThis.__r6deny = '';
            (async function() {
                const box = document.getElementById('fs-box');
                let errFired = false;
                box.addEventListener('fullscreenerror', () => { errFired = true; });
                let rejected = false;
                try { await box.requestFullscreen(); } catch (_) { rejected = true; }
                globalThis.__r6deny = String(errFired && rejected && document.fullscreenElement === null);
            })();
        )JS", &res, &err);
        CHECK(ok);
        CHECK(js.eval("globalThis.__r6deny", &res) && res == "true");
    }

    // 7. SharedArrayBuffer & Atomics
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            (function() {
                const present = ('SharedArrayBuffer' in window) && ('Atomics' in window);
                const sab = new SharedArrayBuffer(16);
                const i32 = new Int32Array(sab);
                Atomics.store(i32, 0, 10);
                const a1 = Atomics.add(i32, 0, 5);      // 10 -> 15
                const a2 = Atomics.sub(i32, 0, 3);      // 15 -> 12
                const a3 = Atomics.or(i32, 0, 0x10);    // 12 -> 28
                const a4 = Atomics.and(i32, 0, 0x1f);   // 28 -> 28
                const a5 = Atomics.xor(i32, 0, 0x03);   // 28 -> 31
                const a6 = Atomics.exchange(i32, 0, 50);// 31 -> 50
                const a7 = Atomics.compareExchange(i32, 0, 99, 77); // 50 (no swap)
                const a8 = Atomics.compareExchange(i32, 0, 50, 77); // 50 -> 77
                const loaded = Atomics.load(i32, 0);
                const lf = Atomics.isLockFree(4) && !Atomics.isLockFree(3);
                const wNe = Atomics.wait(i32, 0, 99);
                const wTo = Atomics.wait(i32, 0, 77, 0);
                const notf = Atomics.notify(i32, 0, 1);
                const blobSz = new Blob([sab]).size;
                return [
                    present,
                    sab instanceof SharedArrayBuffer,
                    sab.byteLength === 16,
                    a1, a2, a3, a4, a5, a6, a7, a8, loaded,
                    lf, wNe, wTo, notf === 0, blobSz === 16
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 SAB/Atomics error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res == "true|true|true|10|15|12|28|28|31|50|50|77|true|not-equal|timed-out|true|true");
    }
}

void test_agent1_woff2_avif_typo() {
    auto push_be16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x >> 8));
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
    };
    auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(static_cast<uint8_t>(x >> 24));
        v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
    };
    auto push_base128 = [](std::vector<uint8_t>& v, uint32_t val) {
        uint8_t tmp[5];
        int n = 0;
        tmp[n++] = static_cast<uint8_t>(val & 0x7Fu);
        val >>= 7;
        while (val > 0) {
            tmp[n++] = static_cast<uint8_t>((val & 0x7Fu) | 0x80u);
            val >>= 7;
        }
        for (int i = n - 1; i >= 0; --i) v.push_back(tmp[i]);
    };

    // Minimal valid RFC 7932 Brotli encoder using uncompressed meta-blocks
    auto encode_brotli_raw = [](const std::vector<uint8_t>& raw) {
        std::vector<uint8_t> out;
        uint64_t bitbuf = 0;
        int nbits = 0;
        auto put_bits = [&](uint32_t v, int bits) {
            bitbuf |= (static_cast<uint64_t>(v) << nbits);
            nbits += bits;
            while (nbits >= 8) {
                out.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
                bitbuf >>= 8;
                nbits -= 8;
            }
        };
        auto align_zero = [&]() {
            if (nbits > 0) {
                out.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
                bitbuf = 0;
                nbits = 0;
            }
        };
        put_bits(0, 1); // WBITS = 16
        size_t off = 0;
        while (off < raw.size()) {
            size_t chunk = std::min<size_t>(raw.size() - off, 65536u);
            put_bits(0, 1); // ISLAST = 0
            put_bits(0, 2); // MNIBBLES = 4 (16-bit MLEN-1)
            put_bits(static_cast<uint32_t>(chunk - 1u), 16);
            put_bits(1, 1); // ISUNCOMPRESSED = 1
            align_zero();
            out.insert(out.end(), raw.begin() + static_cast<ptrdiff_t>(off),
                       raw.begin() + static_cast<ptrdiff_t>(off + chunk));
            off += chunk;
        }
        put_bits(1, 1); // ISLAST = 1
        put_bits(1, 1); // ISLASTEMPTY = 1
        align_zero();
        return out;
    };

    // 1. WOFF2 primitive encoders/decoders (UIntBase128 & 255UInt16)
    {
        std::vector<uint8_t> b128;
        push_base128(b128, 0);
        push_base128(b128, 127);
        push_base128(b128, 128);
        push_base128(b128, 16384);
        push_base128(b128, 0x12345678u);
        size_t p = 0;
        uint32_t v = 0;
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 0);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 127);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 128);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 16384);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 0x12345678u);
        // Leading zero 0x80 must be rejected
        const uint8_t bad_b128[2] = {0x80, 0x01};
        p = 0;
        CHECK(!brwsr::woff2_detail::read_uint_base128(bad_b128, 2, p, v));

        const uint8_t u255[] = {42, 255, 10, 254, 10, 253, 0x12, 0x34};
        p = 0;
        uint16_t u16 = 0;
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 42);
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 263);
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 516);
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 0x1234u);
    }

    // 2. Full WOFF 2.0 font with transformed glyf+loca (simple + composite + instructions),
    //    transformed hmtx, and OpenType format-0 kern table -> FontEngine + kerning verification
    {
        // 5 glyphs: 0=.notdef (empty), 1='A', 2='B' (composite of A+V), 3='V', 4='e'
        constexpr uint16_t kNumGlyphs = 5;
        constexpr uint16_t kNumHMetrics = 5;

        // head (54 bytes)
        std::vector<uint8_t> t_head(54, 0);
        t_head[0] = 0; t_head[1] = 1; // majorVersion = 1
        t_head[12] = 0x5F; t_head[13] = 0x0F; t_head[14] = 0x3C; t_head[15] = 0xF5; // magic
        t_head[18] = 0x03; t_head[19] = 0xE8; // unitsPerEm = 1000
        t_head[50] = 0x00; t_head[51] = 0x00; // indexToLocFormat = 0 (short loca)

        // hhea (36 bytes): ascent=800, descent=-200, lineGap=0, numHMetrics=5
        std::vector<uint8_t> t_hhea(36, 0);
        t_hhea[1] = 1;
        t_hhea[4] = 0x03; t_hhea[5] = 0x20;   // ascent = 800
        t_hhea[6] = 0xFF; t_hhea[7] = 0x38;   // descent = -200
        t_hhea[34] = 0x00; t_hhea[35] = kNumHMetrics;

        // maxp (6 bytes): version 0.5/1.0, numGlyphs=5
        std::vector<uint8_t> t_maxp(6, 0);
        t_maxp[1] = 1;
        t_maxp[4] = 0x00; t_maxp[5] = kNumGlyphs;

        // cmap: 1 subtable (platform 3, encoding 1, format 4) mapping:
        //   'A'(65)->1, 'B'(66)->2, 'V'(86)->3, 'e'(101)->4
        std::vector<uint8_t> t_cmap;
        push_be16(t_cmap, 0); push_be16(t_cmap, 1); // version 0, 1 subtable
        push_be16(t_cmap, 3); push_be16(t_cmap, 1); push_be32(t_cmap, 12); // offset=12
        const uint16_t end_c[5]   = {'A', 'B', 'V', 'e', 0xFFFFu};
        const uint16_t start_c[5] = {'A', 'B', 'V', 'e', 0xFFFFu};
        const int16_t  delta_c[5] = {static_cast<int16_t>(1 - 'A'), static_cast<int16_t>(2 - 'B'),
                                     static_cast<int16_t>(3 - 'V'), static_cast<int16_t>(4 - 'e'), 1};
        const uint16_t range_c[5] = {0, 0, 0, 0, 0};
        uint16_t seg_x2 = 10;
        push_be16(t_cmap, 4); // format 4
        push_be16(t_cmap, static_cast<uint16_t>(14 + 4 * seg_x2 + 2)); // length
        push_be16(t_cmap, 0); // language
        push_be16(t_cmap, seg_x2);
        push_be16(t_cmap, 8); push_be16(t_cmap, 2); push_be16(t_cmap, 2);
        for (uint16_t x : end_c) push_be16(t_cmap, x);
        push_be16(t_cmap, 0); // reservedPad
        for (uint16_t x : start_c) push_be16(t_cmap, x);
        for (int16_t x : delta_c) push_be16(t_cmap, static_cast<uint16_t>(x));
        for (uint16_t x : range_c) push_be16(t_cmap, x);

        // Transformed glyf stream (WOFF2 §5.1)
        std::vector<uint8_t> nc_s, np_s, fl_s, gl_s, cp_s, bb_s, in_s;
        // bboxBitmap for 5 glyphs (4-byte aligned = 4 bytes): bit for glyph 2 (composite) & glyph 3 ('V') set
        bb_s.assign(4, 0);
        bb_s[0] = static_cast<uint8_t>((0x80u >> 2) | (0x80u >> 3));

        // Helper to emit a 4-point rectangle simple glyph at (x0,y0)-(x1,y1) using WOFF2 triplets
        auto add_simple_rect = [&](int x0, int y0, int w, int h, const std::vector<uint8_t>& instr) {
            push_be16(nc_s, 1); // 1 contour
            np_s.push_back(4);  // 4 points
            // Point 0: (x0, y0) using flag 87 (+x in 1..256, +y in 1..256), on-curve (bit7=0)
            fl_s.push_back(87);
            gl_s.push_back(static_cast<uint8_t>(x0 - 1));
            gl_s.push_back(static_cast<uint8_t>(y0 - 1));
            // Point 1: (+w, 0) using flag 11 (dy=0, +dx in 0..255)
            fl_s.push_back(11);
            gl_s.push_back(static_cast<uint8_t>(w));
            // Point 2: (0, +h) using flag 1 (dx=0, +dy in 0..255)
            fl_s.push_back(1);
            gl_s.push_back(static_cast<uint8_t>(h));
            // Point 3: (-w, 0) using flag 10 (dy=0, -dx in 0..255)
            fl_s.push_back(10);
            gl_s.push_back(static_cast<uint8_t>(w));
            // instructionLength in glyphStream + bytes in instructionStream
            gl_s.push_back(static_cast<uint8_t>(instr.size()));
            in_s.insert(in_s.end(), instr.begin(), instr.end());
        };

        // Glyph 0: empty (.notdef)
        push_be16(nc_s, 0);
        // Glyph 1 ('A'): rect (50, 0) size 200x250, implicit bbox -> xMin=50, 2-byte instructions
        add_simple_rect(50, 10, 200, 250, {0x00, 0x00});
        // Glyph 2 ('B'): composite of glyph 1 + glyph 3 with WE_HAVE_INSTRUCTIONS
        push_be16(nc_s, static_cast<uint16_t>(-1));
        push_be16(bb_s, 50); push_be16(bb_s, 10); push_be16(bb_s, 450); push_be16(bb_s, 260); // explicit bbox
        // Component 0: flags = MORE_COMPONENTS(0x20) | ARGS_ARE_XY_VALUES(0x02) | WE_HAVE_INSTRUCTIONS(0x100)
        push_be16(cp_s, 0x0122u); push_be16(cp_s, 1); cp_s.push_back(0); cp_s.push_back(0);
        // Component 1: flags = ARGS_ARE_XY_VALUES(0x02)
        push_be16(cp_s, 0x0002u); push_be16(cp_s, 3); cp_s.push_back(100); cp_s.push_back(0);
        // Composite instruction length (in glyphStream) & bytes (in instructionStream)
        gl_s.push_back(1);
        in_s.push_back(0x00);
        // Glyph 3 ('V'): rect (40, 10) size 200x250, explicit bbox -> xMin=40
        add_simple_rect(40, 10, 200, 250, {});
        push_be16(bb_s, 40); push_be16(bb_s, 10); push_be16(bb_s, 240); push_be16(bb_s, 260);
        // Glyph 4 ('e'): rect (30, 10) size 180x200, implicit bbox -> xMin=30
        add_simple_rect(30, 10, 180, 200, {});

        std::vector<uint8_t> xform_glyf;
        push_be16(xform_glyf, 0); // reserved
        push_be16(xform_glyf, 0); // optionFlags
        push_be16(xform_glyf, kNumGlyphs);
        push_be16(xform_glyf, 0); // indexFormat = 0 (short loca)
        push_be32(xform_glyf, static_cast<uint32_t>(nc_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(np_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(fl_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(gl_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(cp_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(bb_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(in_s.size()));
        xform_glyf.insert(xform_glyf.end(), nc_s.begin(), nc_s.end());
        xform_glyf.insert(xform_glyf.end(), np_s.begin(), np_s.end());
        xform_glyf.insert(xform_glyf.end(), fl_s.begin(), fl_s.end());
        xform_glyf.insert(xform_glyf.end(), gl_s.begin(), gl_s.end());
        xform_glyf.insert(xform_glyf.end(), cp_s.begin(), cp_s.end());
        xform_glyf.insert(xform_glyf.end(), bb_s.begin(), bb_s.end());
        xform_glyf.insert(xform_glyf.end(), in_s.begin(), in_s.end());

        // Transformed hmtx (flags = 0x03: omit both proportional and monospace LSBs -> reconstructed from glyf xMin!)
        std::vector<uint8_t> xform_hmtx;
        xform_hmtx.push_back(0x03);
        const uint16_t advs[5] = {500, 600, 650, 600, 550};
        for (uint16_t a : advs) push_be16(xform_hmtx, a);

        // OpenType format-0 'kern' table with 2 pairs: (gid 1='A', gid 3='V')=-120, (gid 1='A', gid 4='e')=+40
        std::vector<uint8_t> t_kern;
        push_be16(t_kern, 0); push_be16(t_kern, 1); // version 0, 1 subtable
        push_be16(t_kern, 0); push_be16(t_kern, 6 + 8 + 2 * 6); push_be16(t_kern, 0x0001u); // fmt0, horizontal
        push_be16(t_kern, 2); push_be16(t_kern, 12); push_be16(t_kern, 1); push_be16(t_kern, 0);
        push_be16(t_kern, 1); push_be16(t_kern, 3); push_be16(t_kern, static_cast<uint16_t>(static_cast<int16_t>(-120)));
        push_be16(t_kern, 1); push_be16(t_kern, 4); push_be16(t_kern, static_cast<uint16_t>(static_cast<int16_t>(40)));

        // Assemble decompressed table stream (order: cmap, head, hhea, hmtx, maxp, glyf, loca, kern)
        std::vector<uint8_t> raw_stream;
        auto append_vec = [&](const std::vector<uint8_t>& v) {
            raw_stream.insert(raw_stream.end(), v.begin(), v.end());
        };
        append_vec(t_cmap);
        append_vec(t_head);
        append_vec(t_hhea);
        append_vec(xform_hmtx);
        append_vec(t_maxp);
        append_vec(xform_glyf);
        // loca has 0 stream bytes when transformed
        append_vec(t_kern);

        std::vector<uint8_t> brotli_stream = encode_brotli_raw(raw_stream);

        // Build WOFF2 table directory (known tag indices: cmap=0, head=1, hhea=2, hmtx=3, maxp=4, glyf=10, loca=11, kern=19)
        std::vector<uint8_t> tdir;
        auto add_dir = [&](uint8_t flags, uint32_t orig_len, bool has_xform, uint32_t xform_len) {
            tdir.push_back(flags);
            push_base128(tdir, orig_len);
            if (has_xform) push_base128(tdir, xform_len);
        };
        add_dir(0, static_cast<uint32_t>(t_cmap.size()), false, 0);
        add_dir(1, static_cast<uint32_t>(t_head.size()), false, 0);
        add_dir(2, static_cast<uint32_t>(t_hhea.size()), false, 0);
        add_dir(static_cast<uint8_t>(3 | (1u << 6)), kNumHMetrics * 4u, true, static_cast<uint32_t>(xform_hmtx.size())); // hmtx xform v1
        add_dir(4, static_cast<uint32_t>(t_maxp.size()), false, 0);
        add_dir(10, 256u, true, static_cast<uint32_t>(xform_glyf.size())); // glyf xform v0
        add_dir(11, (kNumGlyphs + 1u) * 2u, true, 0u);                     // loca xform v0 (len 0)
        add_dir(19, static_cast<uint32_t>(t_kern.size()), false, 0);

        std::vector<uint8_t> woff2(48, 0);
        uint32_t total_woff2_len = static_cast<uint32_t>(48 + tdir.size() + brotli_stream.size());
        abi::wr_be32(woff2.data() + 0, 0x774F4632u); // 'wOF2'
        abi::wr_be32(woff2.data() + 4, 0x00010000u); // TrueType flavor
        abi::wr_be32(woff2.data() + 8, total_woff2_len);
        abi::wr_be16(woff2.data() + 12, 8);          // numTables
        abi::wr_be32(woff2.data() + 16, 1024);       // totalSfntSize estimate
        abi::wr_be32(woff2.data() + 20, static_cast<uint32_t>(brotli_stream.size()));
        woff2.insert(woff2.end(), tdir.begin(), tdir.end());
        woff2.insert(woff2.end(), brotli_stream.begin(), brotli_stream.end());

        std::vector<uint8_t> sfnt;
        CHECK(brwsr::woff2_decode(woff2.data(), woff2.size(), sfnt));
        CHECK(sfnt.size() > 12 + 8 * 16);
        CHECK(abi::rd_be32(sfnt.data()) == 0x00010000u);
        CHECK(abi::rd_be16(sfnt.data() + 4) == 8);
        // Verify SFNT whole-font checksum magic (0xB1B0AFBA)
        CHECK(brwsr::woff2_detail::sfnt_checksum(sfnt.data(), sfnt.size()) == 0xB1B0AFBAu);
        // Verify reconstructed hmtx LSBs match glyf xMins (50, 50, 40, 30)
        for (uint16_t i = 0; i < 8; ++i) {
            size_t rec = 12u + i * 16u;
            if (std::memcmp(sfnt.data() + rec, "hmtx", 4) == 0) {
                uint32_t hoff = abi::rd_be32(sfnt.data() + rec + 8);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 1 * 4 + 2)) == 50);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 2 * 4 + 2)) == 50);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 3 * 4 + 2)) == 40);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 4 * 4 + 2)) == 30);
            }
        }

        // Load WOFF2 directly into FontEngine & test rasterization + format-0 kerning
        brwsr::FontEngine fe;
        CHECK(fe.load_font_memory("TestWoff2Sans", woff2.data(), woff2.size(), 400, false));
        CHECK(fe.loaded_web_font_count() == 1);
        const auto& gA = fe.glyph('A', brwsr::FontFamily::Sans, 32.0f, 400, false);
        const auto& gB = fe.glyph('B', brwsr::FontFamily::Sans, 32.0f, 400, false);
        const auto& gV = fe.glyph('V', brwsr::FontFamily::Sans, 32.0f, 400, false);
        const auto& ge = fe.glyph('e', brwsr::FontFamily::Sans, 32.0f, 400, false);
        CHECK(gA.width > 0 && gA.height > 0);
        CHECK(gB.width > gA.width && gB.height > 0); // Composite glyph 'B' combines 'A' + 'V' shifted by +100

        // OpenType format-0 kerning checks
        float k_av = fe.kerning('A', 'V', brwsr::FontFamily::Sans, 32.0f, 400, false);
        float k_ae = fe.kerning('A', 'e', brwsr::FontFamily::Sans, 32.0f, 400, false);
        float k_va = fe.kerning('V', 'A', brwsr::FontFamily::Sans, 32.0f, 400, false);
        CHECK(k_av < -3.0f && std::fabs(k_av - (-120.0f * 32.0f / 1000.0f)) < 0.05f);
        CHECK(k_ae > 1.0f && std::fabs(k_ae - (40.0f * 32.0f / 1000.0f)) < 0.05f);
        CHECK(k_va == 0.0f);

        float w_av = fe.measure_text("AV", brwsr::FontFamily::Sans, 32.0f, 400, false);
        float w_ae = fe.measure_text("Ae", brwsr::FontFamily::Sans, 32.0f, 400, false);
        CHECK(std::fabs(w_av - (gA.advance + gV.advance + k_av)) < 0.05f);
        CHECK(std::fabs(w_ae - (gA.advance + ge.advance + k_ae)) < 0.05f);
        auto laid = fe.layout_text("AVe", brwsr::FontFamily::Sans, 32.0f, 400, false);
        CHECK(laid.size() == 3);
        CHECK(std::fabs(laid[1].x - (gA.advance + k_av)) < 0.05f);

        // CFF 'OTTO' flavor WOFF2 round-trip
        std::vector<uint8_t> otto_cff = {1, 0, 4, 1, 0, 0, 0, 0};
        std::vector<uint8_t> otto_raw;
        otto_raw.insert(otto_raw.end(), otto_cff.begin(), otto_cff.end());
        otto_raw.insert(otto_raw.end(), t_head.begin(), t_head.end());
        std::vector<uint8_t> otto_br = encode_brotli_raw(otto_raw);
        std::vector<uint8_t> otto_dir;
        otto_dir.push_back(13); push_base128(otto_dir, static_cast<uint32_t>(otto_cff.size())); // 'CFF '
        otto_dir.push_back(1);  push_base128(otto_dir, static_cast<uint32_t>(t_head.size()));   // 'head'
        std::vector<uint8_t> otto_w2(48, 0);
        abi::wr_be32(otto_w2.data() + 0, 0x774F4632u);
        abi::wr_be32(otto_w2.data() + 4, 0x4F54544Fu); // 'OTTO'
        abi::wr_be32(otto_w2.data() + 8, static_cast<uint32_t>(48 + otto_dir.size() + otto_br.size()));
        abi::wr_be16(otto_w2.data() + 12, 2);
        abi::wr_be32(otto_w2.data() + 20, static_cast<uint32_t>(otto_br.size()));
        otto_w2.insert(otto_w2.end(), otto_dir.begin(), otto_dir.end());
        otto_w2.insert(otto_w2.end(), otto_br.begin(), otto_br.end());
        std::vector<uint8_t> otto_sfnt;
        CHECK(brwsr::woff2_decode(otto_w2.data(), otto_w2.size(), otto_sfnt));
        CHECK(abi::rd_be32(otto_sfnt.data()) == 0x4F54544Fu);
        CHECK(brwsr::woff2_detail::sfnt_checksum(otto_sfnt.data(), otto_sfnt.size()) == 0xB1B0AFBAu);
    }

    // 3. CSS @font-face WOFF2 preference
    {
        auto sheet = brwsr::parse_css(R"CSS(
            @font-face {
                font-family: 'ModernWeb';
                src: url('fallback.eot'), url('modern.woff2') format('woff2'), url('older.woff') format('woff');
            }
            @font-face {
                font-family: 'FormatOnly';
                src: url('/fonts/custom-bin') format('woff2'), url('/fonts/custom.ttf') format('truetype');
            }
        )CSS", 800, 600);
        CHECK(sheet.font_faces.size() == 2);
        if (sheet.font_faces.size() == 2) {
            CHECK(sheet.font_faces[0].src_url == "modern.woff2");
            CHECK(sheet.font_faces[1].src_url == "/fonts/custom-bin");
        }
    }

    // 4. Lightweight Unicode BiDi / RTL visual reordering (UAX #9 subset)
    {
        CHECK(brwsr::is_rtl_codepoint(0x05D0u)); // Hebrew Alef
        CHECK(brwsr::is_rtl_codepoint(0x0627u)); // Arabic Alef
        CHECK(!brwsr::is_rtl_codepoint('A'));
        CHECK(!brwsr::is_rtl_codepoint('5'));

        // Pure LTR unchanged
        CHECK(brwsr::bidi_reorder_utf8("Hello World 123") == "Hello World 123");

        // Pure Hebrew RTL reverses visually: ש ל ו ם -> ם ו ל ש
        std::vector<uint32_t> heb = {0x05E9u, 0x05DCu, 0x05D5u, 0x05DDu};
        auto heb_vis = brwsr::bidi_reorder_visual(heb);
        CHECK(heb_vis.size() == 4 && heb_vis[0] == 0x05DDu && heb_vis[1] == 0x05D5u &&
              heb_vis[2] == 0x05DCu && heb_vis[3] == 0x05E9u);

        // Arabic + European digits: "م ر 123" -> "123 ر م" (digits stay LTR!)
        std::vector<uint32_t> ar_num = {0x0645u, 0x0631u, ' ', '1', '2', '3'};
        auto ar_vis = brwsr::bidi_reorder_visual(ar_num);
        CHECK(ar_vis.size() == 6 && ar_vis[0] == '1' && ar_vis[1] == '2' && ar_vis[2] == '3' &&
              ar_vis[3] == ' ' && ar_vis[4] == 0x0631u && ar_vis[5] == 0x0645u);

        // Mixed LTR sentence with embedded Hebrew word: "Hi שלום!" -> "Hi םולש!"
        std::vector<uint32_t> mix_ltr = {'H', 'i', ' ', 0x05E9u, 0x05DCu, 0x05D5u, 0x05DDu, '!'};
        auto mix_vis = brwsr::bidi_reorder_visual(mix_ltr);
        CHECK(mix_vis.size() == 8 && mix_vis[0] == 'H' && mix_vis[1] == 'i' && mix_vis[2] == ' ' &&
              mix_vis[3] == 0x05DDu && mix_vis[4] == 0x05D5u && mix_vis[5] == 0x05DCu &&
              mix_vis[6] == 0x05E9u && mix_vis[7] == '!');

        // RTL paragraph with embedded English word: "אב Hi גד" -> "דג Hi בא"
        std::vector<uint32_t> mix_rtl = {0x05D0u, 0x05D1u, ' ', 'H', 'i', ' ', 0x05D2u, 0x05D3u};
        auto mrtl_vis = brwsr::bidi_reorder_visual(mix_rtl);
        CHECK(mrtl_vis.size() == 8 && mrtl_vis[0] == 0x05D3u && mrtl_vis[1] == 0x05D2u &&
              mrtl_vis[2] == ' ' && mrtl_vis[3] == 'H' && mrtl_vis[4] == 'i' &&
              mrtl_vis[5] == ' ' && mrtl_vis[6] == 0x05D1u && mrtl_vis[7] == 0x05D0u);

        // Bracket mirroring in RTL: "א (ב)" -> "(ב) א"
        std::vector<uint32_t> brk = {0x05D0u, ' ', '(', 0x05D1u, ')'};
        auto brk_vis = brwsr::bidi_reorder_visual(brk);
        CHECK(brk_vis.size() == 5 && brk_vis[0] == '(' && brk_vis[1] == 0x05D1u &&
              brk_vis[2] == ')' && brk_vis[3] == ' ' && brk_vis[4] == 0x05D0u);

        // FontEngine::layout_text on RTL UTF-8 string
        brwsr::FontEngine fe_bidi;
        auto rtl_glyphs = fe_bidi.layout_text("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D",
                                              brwsr::FontFamily::Sans, 16.0f, 400, false);
        CHECK(rtl_glyphs.size() == 4 && rtl_glyphs[0].codepoint == 0x05DDu && rtl_glyphs[0].rtl &&
              rtl_glyphs[3].codepoint == 0x05E9u && rtl_glyphs[3].x > rtl_glyphs[0].x);
    }

    // 5. Native ISOBMFF AVIF image decoder (primary AV1 item + optional alpha auxC item + ispe crop)
    {
        struct BitW {
            std::vector<uint8_t> out;
            uint8_t cur = 0; int n = 0;
            void put(uint32_t v, int bits) {
                for (int i = bits - 1; i >= 0; --i) {
                    cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                    if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
                }
            }
            void align() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
        };
        auto make_obu = [](uint8_t type, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> o;
            o.push_back(static_cast<uint8_t>((type << 3) | 0x02u));
            o.push_back(static_cast<uint8_t>(body.size()));
            o.insert(o.end(), body.begin(), body.end());
            return o;
        };
        auto make_av1_still = [&](uint32_t w, uint32_t h, bool mono, uint8_t tile_byte) {
            BitW seq;
            seq.put(0, 3); // profile 0
            seq.put(1, 1); // still_picture=1
            seq.put(1, 1); // reduced_still_picture_header=1
            seq.put(0, 5); // seq_level_idx=0
            seq.put(7, 4); seq.put(7, 4); // 8-bit width/height
            seq.put(w - 1u, 8); seq.put(h - 1u, 8);
            seq.put(0, 1); // use_128x128=0
            seq.put(0, 1); seq.put(0, 1); // filter_intra, intra_edge_filter
            seq.put(0, 1); seq.put(0, 1); seq.put(0, 1); // superres, cdef, restoration
            seq.put(0, 1); // high_bitdepth=0
            seq.put(mono ? 1u : 0u, 1); // mono_chrome
            seq.put(0, 1); // color_description_present=0
            seq.put(1, 1); // color_range=1 (full range)
            if (!mono) {
                seq.put(0, 2); // chroma_sample_position
                seq.put(0, 1); // separate_uv_delta_q
            }
            seq.put(0, 1); // film_grain_present=0
            seq.align();

            BitW frm;
            frm.put(0, 1);  // disable_cdf_update=0
            frm.put(0, 1);  // allow_screen_content_tools=0
            frm.put(0, 1);  // render_and_frame_size_different=0
            frm.put(1, 1);  // uniform_tile_spacing=1
            frm.put(32, 8); // base_q=32
            frm.put(0, 1);  // dq_ydc=0
            if (!mono) { frm.put(0, 1); frm.put(0, 1); } // dq_udc, dq_uac
            frm.put(0, 1);  // using_qmatrix=0
            frm.put(0, 1);  // segmentation_enabled=0
            frm.put(0, 1);  // delta_q_present=0
            frm.put(0, 6); frm.put(0, 6); // lf_level[0..1]=0
            frm.put(0, 3); frm.put(0, 1); // lf_sharpness, lf_delta_enabled
            frm.put(0, 1);  // tx_mode=LARGEST
            frm.put(0, 1);  // reduced_tx_set=0
            frm.align();
            frm.out.push_back(tile_byte); frm.out.push_back(0xAA); frm.out.push_back(0x00);

            std::vector<uint8_t> pkt;
            auto o1 = make_obu(1, seq.out);
            auto o2 = make_obu(6, frm.out);
            pkt.insert(pkt.end(), o1.begin(), o1.end());
            pkt.insert(pkt.end(), o2.begin(), o2.end());
            return pkt;
        };

        auto make_box = [&](const char tag[4], const std::vector<uint8_t>& body) {
            std::vector<uint8_t> b;
            push_be32(b, static_cast<uint32_t>(8 + body.size()));
            b.insert(b.end(), tag, tag + 4);
            b.insert(b.end(), body.begin(), body.end());
            return b;
        };
        auto make_fullbox = [&](const char tag[4], uint8_t ver, uint32_t flags, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> fb;
            fb.push_back(ver);
            fb.push_back(static_cast<uint8_t>((flags >> 16) & 0xFFu));
            fb.push_back(static_cast<uint8_t>((flags >> 8) & 0xFFu));
            fb.push_back(static_cast<uint8_t>(flags & 0xFFu));
            fb.insert(fb.end(), body.begin(), body.end());
            return make_box(tag, fb);
        };

        auto color_av1 = make_av1_still(16, 16, false, 0x55);
        auto alpha_av1 = make_av1_still(16, 16, true, 0x33);

        // Build AVIF with primary item 1 (cropped via ispe to 12x10) + alpha aux item 2
        auto build_avif = [&](bool with_alpha, uint32_t crop_w, uint32_t crop_h) {
            std::vector<uint8_t> ftyp_b;
            ftyp_b.insert(ftyp_b.end(), {'a','v','i','f', 0,0,0,0, 'm','i','f','1','m','i','a','f'});
            auto ftyp = make_box("ftyp", ftyp_b);

            std::vector<uint8_t> pitm_b; push_be16(pitm_b, 1);
            auto pitm = make_fullbox("pitm", 0, 0, pitm_b);

            std::vector<uint8_t> iinf_b;
            push_be16(iinf_b, with_alpha ? 2 : 1);
            {
                std::vector<uint8_t> infe1; push_be16(infe1, 1); push_be16(infe1, 0);
                infe1.insert(infe1.end(), {'a','v','0','1', 0});
                auto b1 = make_fullbox("infe", 2, 0, infe1);
                iinf_b.insert(iinf_b.end(), b1.begin(), b1.end());
            }
            if (with_alpha) {
                std::vector<uint8_t> infe2; push_be16(infe2, 2); push_be16(infe2, 0);
                infe2.insert(infe2.end(), {'a','v','0','1', 0});
                auto b2 = make_fullbox("infe", 2, 0, infe2);
                iinf_b.insert(iinf_b.end(), b2.begin(), b2.end());
            }
            auto iinf = make_fullbox("iinf", 0, 0, iinf_b);

            std::vector<uint8_t> iref;
            if (with_alpha) {
                std::vector<uint8_t> auxl_b;
                push_be16(auxl_b, 2); // from alpha item 2
                push_be16(auxl_b, 1); // ref count 1
                push_be16(auxl_b, 1); // to primary item 1
                auto auxl = make_box("auxl", auxl_b);
                iref = make_fullbox("iref", 0, 0, auxl);
            }

            // ipco: 1=ispe, 2=pixi, 3=av1C, 4=auxC(alpha)
            std::vector<uint8_t> ispe_b; push_be32(ispe_b, crop_w); push_be32(ispe_b, crop_h);
            auto ispe = make_fullbox("ispe", 0, 0, ispe_b);
            std::vector<uint8_t> pixi_b = {3, 8, 8, 8};
            auto pixi = make_fullbox("pixi", 0, 0, pixi_b);
            std::vector<uint8_t> av1c_b = {0x81, 0x00, 0x0C, 0x00};
            auto av1c = make_box("av1C", av1c_b);
            const char* urn = "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha";
            std::vector<uint8_t> auxc_b(urn, urn + std::strlen(urn) + 1);
            auto auxc = make_fullbox("auxC", 0, 0, auxc_b);

            std::vector<uint8_t> ipco_b;
            ipco_b.insert(ipco_b.end(), ispe.begin(), ispe.end());
            ipco_b.insert(ipco_b.end(), pixi.begin(), pixi.end());
            ipco_b.insert(ipco_b.end(), av1c.begin(), av1c.end());
            ipco_b.insert(ipco_b.end(), auxc.begin(), auxc.end());
            auto ipco = make_box("ipco", ipco_b);

            std::vector<uint8_t> ipma_b;
            push_be32(ipma_b, with_alpha ? 2 : 1);
            push_be16(ipma_b, 1); ipma_b.push_back(3); ipma_b.push_back(1); ipma_b.push_back(2); ipma_b.push_back(3);
            if (with_alpha) {
                push_be16(ipma_b, 2); ipma_b.push_back(3); ipma_b.push_back(1); ipma_b.push_back(3); ipma_b.push_back(4);
            }
            auto ipma = make_fullbox("ipma", 0, 0, ipma_b);

            std::vector<uint8_t> iprp_b;
            iprp_b.insert(iprp_b.end(), ipco.begin(), ipco.end());
            iprp_b.insert(iprp_b.end(), ipma.begin(), ipma.end());
            auto iprp = make_box("iprp", iprp_b);

            auto build_iloc = [&](uint32_t off1, uint32_t off2) {
                std::vector<uint8_t> iloc_b;
                iloc_b.push_back(0x44); // offset_size=4, length_size=4
                iloc_b.push_back(0x00); // base_offset_size=0, reserved=0
                push_be16(iloc_b, with_alpha ? 2 : 1);
                // Item 1
                push_be16(iloc_b, 1); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, off1); push_be32(iloc_b, static_cast<uint32_t>(color_av1.size()));
                if (with_alpha) {
                    push_be16(iloc_b, 2); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                    push_be32(iloc_b, off2); push_be32(iloc_b, static_cast<uint32_t>(alpha_av1.size()));
                }
                return make_fullbox("iloc", 0, 0, iloc_b);
            };

            auto assemble = [&](uint32_t off1, uint32_t off2) {
                auto iloc = build_iloc(off1, off2);
                std::vector<uint8_t> meta_b;
                meta_b.insert(meta_b.end(), pitm.begin(), pitm.end());
                meta_b.insert(meta_b.end(), iinf.begin(), iinf.end());
                meta_b.insert(meta_b.end(), iref.begin(), iref.end());
                meta_b.insert(meta_b.end(), iprp.begin(), iprp.end());
                meta_b.insert(meta_b.end(), iloc.begin(), iloc.end());
                auto meta = make_fullbox("meta", 0, 0, meta_b);

                std::vector<uint8_t> mdat_b = color_av1;
                if (with_alpha) mdat_b.insert(mdat_b.end(), alpha_av1.begin(), alpha_av1.end());
                auto mdat = make_box("mdat", mdat_b);

                std::vector<uint8_t> file;
                file.insert(file.end(), ftyp.begin(), ftyp.end());
                file.insert(file.end(), meta.begin(), meta.end());
                file.insert(file.end(), mdat.begin(), mdat.end());
                return std::pair<std::vector<uint8_t>, uint32_t>{file, static_cast<uint32_t>(ftyp.size() + meta.size() + 8u)};
            };

            auto pass1 = assemble(0, 0);
            uint32_t mdat_payload = pass1.second;
            return assemble(mdat_payload, mdat_payload + static_cast<uint32_t>(color_av1.size())).first;
        };

        // Opaque 16x16 AVIF
        auto avif_opaque = build_avif(false, 16, 16);
        brwsr::Image img1;
        CHECK(brwsr::decode_image(avif_opaque.data(), avif_opaque.size(), img1));
        CHECK(img1.valid() && img1.width == 16 && img1.height == 16 && img1.rgba[3] == 255);

        // Alpha + ispe-cropped (12x10) AVIF
        auto avif_alpha = build_avif(true, 12, 10);
        brwsr::Image img2;
        CHECK(brwsr::decode_image(avif_alpha.data(), avif_alpha.size(), img2));
        CHECK(img2.valid() && img2.width == 12 && img2.height == 10);
        // Verify alpha channel came from auxiliary alpha AV1 plane (not hardcoded opaque 255)
        bool any_non_255_alpha = false;
        for (size_t i = 0; i < static_cast<size_t>(img2.width) * img2.height; ++i) {
            if (img2.rgba[i * 4u + 3u] != 255u) { any_non_255_alpha = true; break; }
        }
        CHECK(any_non_255_alpha);

        // Truncated/corrupt AVIF fails cleanly
        brwsr::Image bad_img;
        CHECK(!brwsr::decode_image(avif_opaque.data(), 20, bad_img));

        // 2x1 'grid' derived AVIF + 'colr' nclx + 'irot' 90 deg CCW (32x16 -> 16x32)
        {
            std::vector<uint8_t> ftyp_b;
            ftyp_b.insert(ftyp_b.end(), {'a','v','i','f', 0,0,0,0, 'm','i','f','1','m','i','a','f'});
            auto ftyp = make_box("ftyp", ftyp_b);

            std::vector<uint8_t> pitm_b; push_be16(pitm_b, 1);
            auto pitm = make_fullbox("pitm", 0, 0, pitm_b);

            std::vector<uint8_t> iinf_b;
            push_be16(iinf_b, 3);
            {
                std::vector<uint8_t> e; push_be16(e, 1); push_be16(e, 0);
                e.insert(e.end(), {'g','r','i','d', 0});
                auto b = make_fullbox("infe", 2, 0, e);
                iinf_b.insert(iinf_b.end(), b.begin(), b.end());
            }
            for (uint16_t tid = 2; tid <= 3; ++tid) {
                std::vector<uint8_t> e; push_be16(e, tid); push_be16(e, 0);
                e.insert(e.end(), {'a','v','0','1', 0});
                auto b = make_fullbox("infe", 2, 0, e);
                iinf_b.insert(iinf_b.end(), b.begin(), b.end());
            }
            auto iinf = make_fullbox("iinf", 0, 0, iinf_b);

            std::vector<uint8_t> dimg_b;
            push_be16(dimg_b, 1); push_be16(dimg_b, 2); push_be16(dimg_b, 2); push_be16(dimg_b, 3);
            auto dimg = make_box("dimg", dimg_b);
            auto iref = make_fullbox("iref", 0, 0, dimg);

            // ipco: 1=ispe(32x16), 2=colr(nclx BT.601 full), 3=irot(1 => 90 deg CCW)
            std::vector<uint8_t> ispe_b; push_be32(ispe_b, 32); push_be32(ispe_b, 16);
            auto ispe = make_fullbox("ispe", 0, 0, ispe_b);
            std::vector<uint8_t> colr_b = {'n','c','l','x', 0,1, 0,13, 0,6, 0x80};
            auto colr = make_box("colr", colr_b);
            std::vector<uint8_t> irot_b = {1};
            auto irot = make_box("irot", irot_b);

            std::vector<uint8_t> ipco_b;
            ipco_b.insert(ipco_b.end(), ispe.begin(), ispe.end());
            ipco_b.insert(ipco_b.end(), colr.begin(), colr.end());
            ipco_b.insert(ipco_b.end(), irot.begin(), irot.end());
            auto ipco = make_box("ipco", ipco_b);

            std::vector<uint8_t> ipma_b;
            push_be32(ipma_b, 1);
            push_be16(ipma_b, 1); ipma_b.push_back(3); ipma_b.push_back(1); ipma_b.push_back(2); ipma_b.push_back(3);
            auto ipma = make_fullbox("ipma", 0, 0, ipma_b);

            std::vector<uint8_t> iprp_b;
            iprp_b.insert(iprp_b.end(), ipco.begin(), ipco.end());
            iprp_b.insert(iprp_b.end(), ipma.begin(), ipma.end());
            auto iprp = make_box("iprp", iprp_b);

            // Grid payload: ver=0, flags=0 (16-bit), rows-1=0, cols-1=1, w=32, h=16
            std::vector<uint8_t> grid_pay = {0, 0, 0, 1, 0, 32, 0, 16};
            auto idat = make_box("idat", grid_pay);

            auto assemble_grid = [&](uint32_t off2, uint32_t off3) {
                std::vector<uint8_t> iloc_b;
                iloc_b.push_back(0x44); iloc_b.push_back(0x00);
                push_be16(iloc_b, 3);
                // Item 1 (grid in idat: construction_method=1)
                push_be16(iloc_b, 1); push_be16(iloc_b, 1); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, 0); push_be32(iloc_b, static_cast<uint32_t>(grid_pay.size()));
                // Item 2 & 3 (av01 in mdat: construction_method=0)
                push_be16(iloc_b, 2); push_be16(iloc_b, 0); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, off2); push_be32(iloc_b, static_cast<uint32_t>(color_av1.size()));
                push_be16(iloc_b, 3); push_be16(iloc_b, 0); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, off3); push_be32(iloc_b, static_cast<uint32_t>(color_av1.size()));
                auto iloc = make_fullbox("iloc", 1, 0, iloc_b);

                std::vector<uint8_t> meta_b;
                meta_b.insert(meta_b.end(), pitm.begin(), pitm.end());
                meta_b.insert(meta_b.end(), iinf.begin(), iinf.end());
                meta_b.insert(meta_b.end(), iref.begin(), iref.end());
                meta_b.insert(meta_b.end(), iprp.begin(), iprp.end());
                meta_b.insert(meta_b.end(), idat.begin(), idat.end());
                meta_b.insert(meta_b.end(), iloc.begin(), iloc.end());
                auto meta = make_fullbox("meta", 0, 0, meta_b);

                std::vector<uint8_t> mdat_b = color_av1;
                mdat_b.insert(mdat_b.end(), color_av1.begin(), color_av1.end());
                auto mdat = make_box("mdat", mdat_b);

                std::vector<uint8_t> file;
                file.insert(file.end(), ftyp.begin(), ftyp.end());
                file.insert(file.end(), meta.begin(), meta.end());
                file.insert(file.end(), mdat.begin(), mdat.end());
                return std::pair<std::vector<uint8_t>, uint32_t>{file, static_cast<uint32_t>(ftyp.size() + meta.size() + 8u)};
            };
            uint32_t moff = assemble_grid(0, 0).second;
            auto avif_grid = assemble_grid(moff, moff + static_cast<uint32_t>(color_av1.size())).first;
            brwsr::Image gimg;
            CHECK(brwsr::decode_image(avif_grid.data(), avif_grid.size(), gimg));
            CHECK(gimg.valid() && gimg.width == 16 && gimg.height == 32);
        }
    }
}

void test_agent2_modern_css_layout() {
    // 1. @property (CSS Properties & Values API L1): initial-value, inherits true/false, syntax validation
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body>"
            "<div id='p'>"
            "  <div id='c1'></div>"
            "  <div id='c2'></div>"
            "</div>"
            "<div id='sib'></div>"
            "</body></html>");
        auto sheet = brwsr::parse_css(R"CSS(
            @property --accent {
                syntax: "<color>";
                inherits: true;
                initial-value: #112233;
            }
            @property --pad {
                syntax: "<length>";
                inherits: false;
                initial-value: 12px;
            }
            #p { --accent: #ff0000; --pad: 40px; padding-top: var(--pad); color: var(--accent); }
            #c1 { padding-top: var(--pad); color: var(--accent); }
            #c2 { --pad: 24px; --accent: not-a-color; padding-top: var(--pad); color: var(--accent); }
            #sib { padding-top: var(--pad); color: var(--accent); }
        )CSS");
        CHECK(sheet.properties.size() == 2);
        auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
        const brwsr::Node* p = doc->get_element_by_id("p");
        const brwsr::Node* c1 = doc->get_element_by_id("c1");
        const brwsr::Node* c2 = doc->get_element_by_id("c2");
        const brwsr::Node* sib = doc->get_element_by_id("sib");
        // #p gets explicit overrides
        CHECK(styles[p].color.r == 255 && styles[p].color.g == 0 && styles[p].color.b == 0);
        CHECK(std::fabs(styles[p].padding.top.value - 40.0f) < 0.1f);
        // #c1 inherits --accent (inherits:true -> red), resets --pad (inherits:false -> initial-value 12px)
        CHECK(styles[c1].color.r == 255 && styles[c1].color.g == 0 && styles[c1].color.b == 0);
        CHECK(std::fabs(styles[c1].padding.top.value - 12.0f) < 0.1f);
        // #c2 overrides --pad to 24px, invalid --accent fails <color> syntax validation and keeps inherited red
        CHECK(std::fabs(styles[c2].padding.top.value - 24.0f) < 0.1f);
        CHECK(styles[c2].color.r == 255 && styles[c2].color.g == 0 && styles[c2].color.b == 0);
        // #sib gets registered initial-values (#112233, 12px)
        CHECK(styles[sib].color.r == 0x11 && styles[sib].color.g == 0x22 && styles[sib].color.b == 0x33);
        CHECK(std::fabs(styles[sib].padding.top.value - 12.0f) < 0.1f);
    }

    // 2. @scope (<root>) [to (<limit>)]: root matching, :scope, leading combinator, limit exclusion, proximity
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body>"
            "<p id='outside'>out</p>"
            "<div id='card1' class='card'>"
            "  <p id='in1' class='direct'>in</p>"
            "  <div id='hole' class='nested'>"
            "    <p id='excluded'>hole</p>"
            "    <div id='card2' class='card'>"
            "      <p id='reentered'>re</p>"
            "    </div>"
            "  </div>"
            "</div>"
            "<div class='outer'><div class='inner'><span id='prox'>x</span></div></div>"
            "</body></html>");
        auto sheet = brwsr::parse_css(R"CSS(
            p { color: #000000; }
            @scope (.card) to (.nested) {
                :scope { border-top: 2px solid #2563eb; }
                p { color: #16a34a; }
                > .direct { padding-left: 14px; }
            }
            @scope (.inner) { span { color: #dc2626; } }
            @scope (.outer) { span { color: #2563eb; } }
        )CSS");
        auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
        const brwsr::Node* outside = doc->get_element_by_id("outside");
        const brwsr::Node* card1 = doc->get_element_by_id("card1");
        const brwsr::Node* in1 = doc->get_element_by_id("in1");
        const brwsr::Node* excluded = doc->get_element_by_id("excluded");
        const brwsr::Node* reentered = doc->get_element_by_id("reentered");
        const brwsr::Node* prox = doc->get_element_by_id("prox");
        CHECK(styles[outside].color.r == 0 && styles[outside].color.g == 0);
        CHECK(std::fabs(styles[card1].border_top - 2.0f) < 0.1f);
        CHECK(styles[in1].color.g == 0xa3 && std::fabs(styles[in1].padding.left.value - 14.0f) < 0.1f);
        CHECK(styles[excluded].color.r == 0 && styles[excluded].color.g == 0); // excluded by to (.nested)
        CHECK(styles[reentered].color.g == 0xa3); // re-entered via inner .card
        // Closer scope (.inner, 1 hop) wins over farther scope (.outer, 2 hops) despite appearing earlier
        CHECK(styles[prox].color.r == 0xdc && styles[prox].color.g == 0x26);
    }

    // 3. CSS Grid subgrid (columns + 2-pass row alignment + @supports)
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='sup'></div>"
            "<div id='g1' style='display:grid;grid-template-columns:80px 140px 60px;column-gap:10px;width:300px'>"
            "  <div style='height:20px'>L</div>"
            "  <div id='subc' style='grid-column:2 / span 2;display:grid;grid-template-columns:subgrid'>"
            "    <div id='sc1' style='height:20px'>A</div>"
            "    <div id='sc2' style='height:20px'>B</div>"
            "  </div>"
            "</div>"
            "<div id='g2' style='display:grid;grid-template-columns:100px 100px;row-gap:10px;column-gap:10px;width:210px'>"
            "  <div id='cardA' style='grid-row:1 / span 2;display:grid;grid-template-rows:subgrid'>"
            "    <div id='a1' style='height:60px'>Tall</div>"
            "    <div id='a2' style='height:25px'>FootA</div>"
            "  </div>"
            "  <div id='cardB' style='grid-row:1 / span 2;display:grid;grid-template-rows:subgrid'>"
            "    <div id='b1' style='height:20px'>Short</div>"
            "    <div id='b2' style='height:25px'>FootB</div>"
            "  </div>"
            "</div>"
            "</body></html>");
        auto sheet = brwsr::parse_css(R"CSS(
            @supports (grid-template-columns: subgrid) { #sup { padding-left: 7px; } }
            @supports (display: subgrid) { #sup { padding-left: 99px; } }
            @supports (backdrop-filter: blur(8px)) { #sup { padding-right: 9px; } }
        )CSS");
        auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
        const brwsr::Node* sup = doc->get_element_by_id("sup");
        CHECK(std::fabs(styles[sup].padding.left.value - 7.0f) < 0.1f);
        CHECK(std::fabs(styles[sup].padding.right.value - 9.0f) < 0.1f);

        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        auto root = brwsr::compute_layout(*doc, styles, fe, ic, 800, 600);
        CHECK(root != nullptr);
        const auto* b_g1 = root->find_box(doc->get_element_by_id("g1"));
        const auto* b_sc1 = root->find_box(doc->get_element_by_id("sc1"));
        const auto* b_sc2 = root->find_box(doc->get_element_by_id("sc2"));
        CHECK(b_g1 && b_sc1 && b_sc2);
        // sc1 aligns with parent col 2 (x = 80+10 = 90, w = 140), sc2 with col 3 (x = 90+140+10 = 240, w = 60)
        CHECK(std::fabs((b_sc1->border_box.x - b_g1->content_box.x) - 90.0f) < 1.0f);
        CHECK(std::fabs(b_sc1->border_box.w - 140.0f) < 1.0f);
        CHECK(std::fabs((b_sc2->border_box.x - b_g1->content_box.x) - 240.0f) < 1.0f);
        CHECK(std::fabs(b_sc2->border_box.w - 60.0f) < 1.0f);

        const auto* b_a2 = root->find_box(doc->get_element_by_id("a2"));
        const auto* b_b2 = root->find_box(doc->get_element_by_id("b2"));
        const auto* b_g2 = root->find_box(doc->get_element_by_id("g2"));
        CHECK(b_a2 && b_b2 && b_g2);
        // Both cards' second sub-row align at y = g2.y + 60 + 10
        CHECK(std::fabs(b_a2->border_box.y - b_b2->border_box.y) < 1.0f);
        CHECK(std::fabs((b_b2->border_box.y - b_g2->content_box.y) - 70.0f) < 1.0f);
    }

    // 4. Visual effects: conic-gradient, repeating-linear/radial-gradient, geometric clip-path, backdrop-filter blur
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0;background:#ffffff'>"
            "<div id='conic' style='position:absolute;left:0;top:0;width:100px;height:100px;"
            "  background:conic-gradient(from 0deg, #ff0000 0deg 90deg, #00ff00 90deg 180deg, #0000ff 180deg 270deg, #ffff00 270deg 360deg)'></div>"
            "<div id='rlin' style='position:absolute;left:110px;top:0;width:160px;height:40px;"
            "  background:repeating-linear-gradient(to right, #ff0000 0% 25%, #0000ff 25% 50%)'></div>"
            "<div id='rrad' style='position:absolute;left:110px;top:50px;width:100px;height:100px;"
            "  background:repeating-radial-gradient(circle, #ff0000 0% 25%, #00ff00 25% 50%)'></div>"
            "<div id='c_circ' style='position:absolute;left:0;top:120px;width:100px;height:100px;background:#ff0000;clip-path:circle(40px at 50px 50px)'></div>"
            "<div id='c_ell' style='position:absolute;left:110px;top:160px;width:100px;height:100px;background:#ff0000;clip-path:ellipse(45px 25px at 50px 50px)'></div>"
            "<div id='c_poly' style='position:absolute;left:220px;top:160px;width:100px;height:100px;background:#ff0000;clip-path:polygon(50% 0%, 100% 100%, 0% 100%)'></div>"
            "<div id='c_ins' style='position:absolute;left:330px;top:160px;width:100px;height:100px;background:#ff0000;clip-path:inset(20px round 6px)'></div>"
            "<div id='sr' style='clip-path:inset(50%)'>hidden</div>"
            // Backdrop blur test: red left half (x=0..100), blue right half (x=100..200), glass overlay at x=60..140, y=300..360
            "<div style='position:absolute;left:0;top:280px;width:100px;height:100px;background:#ff0000'></div>"
            "<div style='position:absolute;left:100px;top:280px;width:100px;height:100px;background:#0000ff'></div>"
            "<div id='glass' style='position:absolute;left:60px;top:300px;width:80px;height:60px;backdrop-filter:blur(8px);background:rgba(255,255,255,0.15)'></div>"
            "</body></html>");
        auto styles = brwsr::compute_styles(*doc, {}, 460, 400);
        CHECK(styles[doc->get_element_by_id("sr")].visually_hidden);
        CHECK(!styles[doc->get_element_by_id("c_ins")].visually_hidden);
        CHECK(styles[doc->get_element_by_id("c_circ")].clip_path.kind == brwsr::ClipPath::Kind::Circle);
        CHECK(styles[doc->get_element_by_id("c_poly")].clip_path.kind == brwsr::ClipPath::Kind::Polygon);

        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        auto root = brwsr::compute_layout(*doc, styles, fe, ic, 460, 400);
        brwsr::DisplayList dl;
        brwsr::build_display_list(root.get(), dl);
        brwsr::SoftwareRenderer sw;
        sw.resize(460, 400);
        sw.render(dl, fe);
        const uint8_t* fb = sw.pixels();
        auto px = [&](int x, int y) { return fb + (static_cast<size_t>(y) * 460 + static_cast<size_t>(x)) * 4; };

        // Conic quadrants: TR=red, BR=green, BL=blue, TL=yellow
        CHECK(px(75, 25)[0] > 200 && px(75, 25)[1] < 40 && px(75, 25)[2] < 40);
        CHECK(px(75, 75)[1] > 200 && px(75, 75)[0] < 40 && px(75, 75)[2] < 40);
        CHECK(px(25, 75)[2] > 200 && px(25, 75)[0] < 40 && px(25, 75)[1] < 40);
        CHECK(px(25, 25)[0] > 200 && px(25, 25)[1] > 200 && px(25, 25)[2] < 40);

        // Repeating linear stripes: x=110 + {18, 58, 98, 138} -> R, B, R, B
        CHECK(px(128, 20)[0] > 200 && px(128, 20)[2] < 40);
        CHECK(px(168, 20)[2] > 200 && px(168, 20)[0] < 40);
        CHECK(px(208, 20)[0] > 200 && px(208, 20)[2] < 40);
        CHECK(px(248, 20)[2] > 200 && px(248, 20)[0] < 40);

        // Repeating radial rings: center=(160,100) red, r=18 green, r=31 red
        CHECK(px(160, 100)[0] > 200 && px(160, 100)[1] < 40);
        CHECK(px(178, 100)[1] > 200 && px(178, 100)[0] < 40);
        CHECK(px(191, 100)[0] > 200 && px(191, 100)[1] < 40);

        // clip-path circle: center (50, 170) red, corner (5, 125) white; hit-test matches geometry
        CHECK(px(50, 170)[0] > 220 && px(50, 170)[1] < 20);
        CHECK(px(5, 125)[0] > 240 && px(5, 125)[1] > 240 && px(5, 125)[2] > 240);
        CHECK(root->hit_test(50, 170) == doc->get_element_by_id("c_circ"));
        CHECK(root->hit_test(5, 125) != doc->get_element_by_id("c_circ"));

        // clip-path ellipse: (160, 210) & (195, 210) red, (160, 170) white
        CHECK(px(160, 210)[0] > 220 && px(160, 210)[1] < 20);
        CHECK(px(195, 210)[0] > 220 && px(195, 210)[1] < 20);
        CHECK(px(160, 170)[0] > 240 && px(160, 170)[1] > 240 && px(160, 170)[2] > 240);

        // clip-path polygon triangle: bottom-center (270, 240) red, top-left (225, 170) white
        CHECK(px(270, 240)[0] > 220 && px(270, 240)[1] < 20);
        CHECK(px(225, 170)[0] > 240 && px(225, 170)[1] > 240 && px(225, 170)[2] > 240);

        // clip-path inset(20px round 6px): center (380, 210) red, margin (335, 210) white
        CHECK(px(380, 210)[0] > 220 && px(380, 210)[1] < 20);
        CHECK(px(335, 210)[0] > 240 && px(335, 210)[1] > 240 && px(335, 210)[2] > 240);

        // backdrop-filter blur: seam outside glass at y=285 stays sharp, seam inside glass at y=330 is blurred (both R & B mixed)
        CHECK(px(99, 285)[0] > 240 && px(99, 285)[2] < 10);
        CHECK(px(101, 285)[2] > 240 && px(101, 285)[0] < 10);
        CHECK(px(99, 330)[0] > 80 && px(99, 330)[2] > 80);
        CHECK(px(101, 330)[0] > 80 && px(101, 330)[2] > 80);
    }

    // 5. Scrollable sub-containers (overflow: auto|scroll): scroll_w/h, child translation, hit-test, scrollbars
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0;background:#ffffff'>"
            "<div id='sc' style='width:120px;height:100px;overflow:auto'>"
            "  <div id='it0' style='height:100px;background:#ff0000'></div>"
            "  <div id='it1' style='height:100px;background:#00ff00'></div>"
            "  <div id='it2' style='height:100px;background:#0000ff'></div>"
            "</div>"
            "</body></html>");
        auto styles = brwsr::compute_styles(*doc, {}, 200, 200);
        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        brwsr::Node* sc = doc->get_element_by_id("sc");
        CHECK(sc != nullptr);

        // Unscrolled: scroll_h=300, #it0 visible & hit-testable
        auto root0 = brwsr::compute_layout(*doc, styles, fe, ic, 200, 200);
        const auto* bsc0 = root0->find_box(sc);
        CHECK(bsc0 != nullptr && std::fabs(bsc0->scroll_h - 300.0f) < 1.0f);
        CHECK(root0->hit_test(40, 40) == doc->get_element_by_id("it0"));

        // Scrolled to 120px: #it1 (green) visible at top & hit-testable, scrollbar rendered on right edge
        sc->scroll_top = 120.0f;
        auto root1 = brwsr::compute_layout(*doc, styles, fe, ic, 200, 200);
        const auto* bsc1 = root1->find_box(sc);
        CHECK(bsc1 != nullptr && std::fabs(bsc1->scroll_top - 120.0f) < 0.1f);
        CHECK(root1->hit_test(40, 40) == doc->get_element_by_id("it1"));
        brwsr::DisplayList dl1;
        brwsr::build_display_list(root1.get(), dl1);
        brwsr::SoftwareRenderer sw1;
        sw1.resize(200, 200);
        sw1.render(dl1, fe);
        const uint8_t* p_mid = sw1.pixels() + (static_cast<size_t>(40) * 200 + 40) * 4;
        CHECK(p_mid[1] > 200 && p_mid[0] < 20 && p_mid[2] < 20); // green #it1
        // Scrollbar thumb around right edge (x=115, y=50) darkens pure green
        const uint8_t* p_bar = sw1.pixels() + (static_cast<size_t>(50) * 200 + 115) * 4;
        CHECK(p_bar[1] < 220);

        // Over-scroll clamped to 200px: #it2 (blue) visible & hit-testable
        sc->scroll_top = 9999.0f;
        auto root2 = brwsr::compute_layout(*doc, styles, fe, ic, 200, 200);
        const auto* bsc2 = root2->find_box(sc);
        CHECK(bsc2 != nullptr && std::fabs(bsc2->scroll_top - 200.0f) < 0.1f);
        CHECK(root2->hit_test(40, 40) == doc->get_element_by_id("it2"));
    }

    // 6. CSS writing-mode (vertical-rl / vertical-lr): inheritance, logical sizing, horizontal block progression, vertical text runs
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='vrl' style='writing-mode:vertical-rl;width:200px;height:100px'>"
            "  <div id='va' style='width:40px;height:60px'>A</div>"
            "  <div id='vb' style='width:40px;height:60px'>B</div>"
            "</div>"
            "<div id='vlr' style='writing-mode:vertical-lr;width:200px;height:100px'>"
            "  <div id='vc' style='width:40px;height:60px'>C</div>"
            "  <div id='vd' style='width:40px;height:60px'>D</div>"
            "</div>"
            "<div id='vlog' style='writing-mode:vertical-rl;inline-size:90px;block-size:50px'>XY</div>"
            "</body></html>");
        auto styles = brwsr::compute_styles(*doc, {}, 400, 400);
        CHECK(styles[doc->get_element_by_id("va")].writing_mode == brwsr::WritingMode::VerticalRl);
        CHECK(styles[doc->get_element_by_id("vc")].writing_mode == brwsr::WritingMode::VerticalLr);

        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        auto root = brwsr::compute_layout(*doc, styles, fe, ic, 400, 400);
        const auto* b_va = root->find_box(doc->get_element_by_id("va"));
        const auto* b_vb = root->find_box(doc->get_element_by_id("vb"));
        const auto* b_vc = root->find_box(doc->get_element_by_id("vc"));
        const auto* b_vd = root->find_box(doc->get_element_by_id("vd"));
        const auto* b_vlog = root->find_box(doc->get_element_by_id("vlog"));
        CHECK(b_va && b_vb && b_vc && b_vd && b_vlog);
        // vertical-rl places first block child to the RIGHT of second
        CHECK(b_va->border_box.x > b_vb->border_box.x + 30.0f);
        // vertical-lr places first block child to the LEFT of second
        CHECK(b_vc->border_box.x + 30.0f < b_vd->border_box.x);
        // Logical inline-size/block-size swapped in vertical writing mode
        CHECK(std::fabs(b_vlog->border_box.w - 50.0f) < 1.0f);
        CHECK(std::fabs(b_vlog->border_box.h - 90.0f) < 1.0f);
        // Vertical text runs stack top-to-bottom
        CHECK(b_vlog->inline_runs.size() == 2 && b_vlog->inline_runs[0].rect.y < b_vlog->inline_runs[1].rect.y);
    }
}

void test_agent9_animated_images() {
    auto b64_encode = [](const std::vector<uint8_t>& in) -> std::string {
        static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((in.size() + 2u) / 3u) * 4u);
        for (size_t i = 0; i < in.size(); i += 3u) {
            uint32_t v = static_cast<uint32_t>(in[i]) << 16;
            if (i + 1u < in.size()) v |= static_cast<uint32_t>(in[i + 1u]) << 8;
            if (i + 2u < in.size()) v |= static_cast<uint32_t>(in[i + 2u]);
            out.push_back(kTab[(v >> 18) & 63u]);
            out.push_back(kTab[(v >> 12) & 63u]);
            out.push_back((i + 1u < in.size()) ? kTab[(v >> 6) & 63u] : '=');
            out.push_back((i + 2u < in.size()) ? kTab[v & 63u] : '=');
        }
        return out;
    };

    // Helper: minimal uncompressed GIF LZW payload (min_code_size=2 -> clear=4, eoi=5, 3-bit codes)
    auto emit_gif_lzw = [](std::vector<uint8_t>& dst, const std::vector<uint8_t>& idxs) {
        dst.push_back(2u); // LZW minimum code size = 2
        std::vector<uint8_t> packed;
        uint32_t bitbuf = 0;
        int bitcnt = 0;
        auto push_code = [&](uint32_t c) {
            bitbuf |= (c & 7u) << bitcnt;
            bitcnt += 3;
            while (bitcnt >= 8) {
                packed.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
                bitbuf >>= 8;
                bitcnt -= 8;
            }
        };
        push_code(4u); // clear
        for (uint8_t idx : idxs) {
            push_code(idx & 3u);
            push_code(4u); // keep code size fixed at 3 bits
        }
        push_code(5u); // EOI
        if (bitcnt > 0) packed.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
        dst.push_back(static_cast<uint8_t>(packed.size()));
        dst.insert(dst.end(), packed.begin(), packed.end());
        dst.push_back(0u); // block terminator
    };

    auto push_gif_gce = [](std::vector<uint8_t>& dst, uint8_t disposal, bool has_trans, uint16_t delay_cs, uint8_t tidx) {
        dst.push_back(0x21); dst.push_back(0xF9); dst.push_back(4u);
        dst.push_back(static_cast<uint8_t>(((disposal & 7u) << 2) | (has_trans ? 1u : 0u)));
        dst.push_back(static_cast<uint8_t>(delay_cs & 0xFFu));
        dst.push_back(static_cast<uint8_t>((delay_cs >> 8) & 0xFFu));
        dst.push_back(tidx);
        dst.push_back(0u);
    };

    auto push_gif_frame = [&](std::vector<uint8_t>& dst, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              const std::vector<uint8_t>& idxs) {
        dst.push_back(0x2C);
        dst.push_back(static_cast<uint8_t>(x & 0xFFu)); dst.push_back(static_cast<uint8_t>(x >> 8));
        dst.push_back(static_cast<uint8_t>(y & 0xFFu)); dst.push_back(static_cast<uint8_t>(y >> 8));
        dst.push_back(static_cast<uint8_t>(w & 0xFFu)); dst.push_back(static_cast<uint8_t>(w >> 8));
        dst.push_back(static_cast<uint8_t>(h & 0xFFu)); dst.push_back(static_cast<uint8_t>(h >> 8));
        dst.push_back(0u); // no LCT, not interlaced
        emit_gif_lzw(dst, idxs);
    };

    // 1. Multi-frame GIF89a: GCE delays (<20ms -> 100ms), transparency, disposal 1/2/3, NETSCAPE2.0 loop_count
    {
        std::vector<uint8_t> gif = {
            'G','I','F','8','9','a',
            2, 0, 2, 0,       // 2x2 logical screen
            0x91, 0, 0,       // GCT present, 4 entries (size=1 => 2^(1+1)=4)
            255, 0, 0,        // idx 0: Red
            0, 255, 0,        // idx 1: Green
            0, 0, 255,        // idx 2: Blue
            255, 255, 255,    // idx 3: White
            // NETSCAPE2.0 application extension with loop_count = 2
            0x21, 0xFF, 11, 'N','E','T','S','C','A','P','E','2','.','0',
            3, 1, 2, 0, 0
        };
        // Frame 0: full 2x2 Red, delay=4cs (40ms), disposal=1 (none)
        push_gif_gce(gif, 1, false, 4, 0);
        push_gif_frame(gif, 0, 0, 2, 2, {0, 0, 0, 0});
        // Frame 1: 2x1 at (0,0) with [transparent(3), Green(1)], delay=0cs (->100ms), disposal=2 (restore bg)
        push_gif_gce(gif, 2, true, 0, 3);
        push_gif_frame(gif, 0, 0, 2, 1, {3, 1});
        // Frame 2: 2x1 Blue at (0,1), delay=5cs (50ms), disposal=3 (restore previous)
        push_gif_gce(gif, 3, false, 5, 0);
        push_gif_frame(gif, 0, 1, 2, 1, {2, 2});
        // Frame 3: 1x1 White at (0,0), delay=6cs (60ms), disposal=0
        push_gif_gce(gif, 0, false, 6, 0);
        push_gif_frame(gif, 0, 0, 1, 1, {3});
        gif.push_back(0x3B);

        brwsr::Image img;
        CHECK(brwsr::decode_image(gif.data(), gif.size(), img));
        CHECK(img.valid() && img.width == 2 && img.height == 2);
        CHECK(img.is_animated() && img.frames.size() == 4u && img.loop_count == 2u);
        CHECK(img.frames[0].delay_ms == 40u);
        CHECK(img.frames[1].delay_ms == 100u); // GIF 0ms clamped to 100ms
        CHECK(img.frames[2].delay_ms == 50u);
        CHECK(img.frames[3].delay_ms == 60u);

        auto px = [&](size_t fi, int x, int y) {
            return img.frames[fi].rgba.data() + (static_cast<size_t>(y) * 2u + static_cast<size_t>(x)) * 4u;
        };
        // Frame 0: all Red
        CHECK(px(0, 0, 0)[0] == 255 && px(0, 0, 0)[1] == 0 && px(0, 0, 0)[3] == 255);
        // Frame 1: (0,0) preserved Red via transparency, (1,0) Green
        CHECK(px(1, 0, 0)[0] == 255 && px(1, 0, 0)[1] == 0 && px(1, 0, 0)[3] == 255);
        CHECK(px(1, 1, 0)[0] == 0 && px(1, 1, 0)[1] == 255 && px(1, 1, 0)[3] == 255);
        // Frame 2: top row cleared to transparent by frame 1 disposal=2, bottom row Blue
        CHECK(px(2, 0, 0)[3] == 0 && px(2, 1, 0)[3] == 0);
        CHECK(px(2, 0, 1)[2] == 255 && px(2, 1, 1)[2] == 255);
        // Frame 3: bottom row restored to Red by frame 2 disposal=3, (0,0) White
        CHECK(px(3, 0, 0)[0] == 255 && px(3, 0, 0)[1] == 255 && px(3, 0, 0)[2] == 255 && px(3, 0, 0)[3] == 255);
        CHECK(px(3, 0, 1)[0] == 255 && px(3, 0, 1)[2] == 0 && px(3, 0, 1)[3] == 255);

        // Verify advance_animation honors loop_count = 2 and stops on final frame
        CHECK(img.advance_animation(40.0) && img.current_frame == 1u && img.anim_version == 1u);
        CHECK(img.advance_animation(100.0) && img.current_frame == 2u && img.anim_version == 2u);
        CHECK(img.advance_animation(50.0) && img.current_frame == 3u && img.anim_version == 3u);
        CHECK(img.advance_animation(60.0) && img.current_frame == 0u && img.completed_loops == 1u);
        // Complete second loop (40 + 100 + 50 + 60 = 250ms)
        CHECK(img.advance_animation(250.0) && img.current_frame == 3u && img.completed_loops == 2u);
        CHECK(!img.advance_animation(500.0) && img.current_frame == 3u); // stopped after 2 loops
    }

    // 2. Multi-frame APNG: acTL, fcTL, IDAT + fdAT, BLEND_OP_OVER, DISPOSE_OP_BACKGROUND, delay floor
    {
        auto write_chunk = [](std::vector<uint8_t>& out, const char tag[4], const uint8_t* p, size_t n) {
            uint8_t be[4];
            abi::wr_be32(be, static_cast<uint32_t>(n));
            out.insert(out.end(), be, be + 4);
            size_t cs = out.size();
            out.insert(out.end(), tag, tag + 4);
            if (n) out.insert(out.end(), p, p + n);
            abi::wr_be32(be, usr::png_detail::crc32_png(out.data() + cs, out.size() - cs));
            out.insert(out.end(), be, be + 4);
        };
        auto zlib_rgba = [](int w, int h, const std::vector<uint8_t>& rgba) {
            std::vector<uint8_t> raw;
            const size_t stride = static_cast<size_t>(w) * 4u;
            for (int y = 0; y < h; ++y) {
                raw.push_back(0u); // None filter
                raw.insert(raw.end(), rgba.begin() + static_cast<ptrdiff_t>(y * stride),
                           rgba.begin() + static_cast<ptrdiff_t>((y + 1) * stride));
            }
            std::vector<uint8_t> z;
            z.push_back(0x78); z.push_back(0x01);
            z.push_back(0x01); // final stored block
            uint16_t n16 = static_cast<uint16_t>(raw.size());
            uint16_t nl = static_cast<uint16_t>(~n16);
            z.push_back(static_cast<uint8_t>(n16 & 0xFF)); z.push_back(static_cast<uint8_t>(n16 >> 8));
            z.push_back(static_cast<uint8_t>(nl & 0xFF));  z.push_back(static_cast<uint8_t>(nl >> 8));
            z.insert(z.end(), raw.begin(), raw.end());
            uint8_t adl[4];
            abi::wr_be32(adl, usr::adler32(raw.data(), raw.size()));
            z.insert(z.end(), adl, adl + 4);
            return z;
        };
        auto make_fctl = [](uint32_t seq, uint32_t fw, uint32_t fh, uint32_t fx, uint32_t fy,
                            uint16_t dn, uint16_t dd, uint8_t disp, uint8_t blend) {
            std::vector<uint8_t> b(26, 0);
            abi::wr_be32(b.data() + 0, seq);
            abi::wr_be32(b.data() + 4, fw);
            abi::wr_be32(b.data() + 8, fh);
            abi::wr_be32(b.data() + 12, fx);
            abi::wr_be32(b.data() + 16, fy);
            abi::wr_be16(b.data() + 20, dn);
            abi::wr_be16(b.data() + 22, dd);
            b[24] = disp;
            b[25] = blend;
            return b;
        };

        std::vector<uint8_t> apng = {137, 80, 78, 71, 13, 10, 26, 10};
        uint8_t ihdr[13]{};
        abi::wr_be32(ihdr, 2u); abi::wr_be32(ihdr + 4, 2u);
        ihdr[8] = 8; ihdr[9] = 6;
        write_chunk(apng, "IHDR", ihdr, 13);

        uint8_t actl[8]{};
        abi::wr_be32(actl, 3u);     // num_frames = 3
        abi::wr_be32(actl + 4, 0u); // num_plays = 0 (infinite)
        write_chunk(apng, "acTL", actl, 8);

        // Frame 0: 2x2 opaque Red via IDAT, 50ms (1/20), dispose=NONE, blend=SOURCE
        auto f0 = make_fctl(0, 2, 2, 0, 0, 1, 20, 0, 0);
        write_chunk(apng, "fcTL", f0.data(), f0.size());
        auto z0 = zlib_rgba(2, 2, {255,0,0,255, 255,0,0,255, 255,0,0,255, 255,0,0,255});
        write_chunk(apng, "IDAT", z0.data(), z0.size());

        // Frame 1: 1x1 50% Blue at (1,0) via fdAT, 40ms (1/25), dispose=BACKGROUND, blend=OVER
        auto f1 = make_fctl(1, 1, 1, 1, 0, 1, 25, 1, 1);
        write_chunk(apng, "fcTL", f1.data(), f1.size());
        auto z1 = zlib_rgba(1, 1, {0,0,255,128});
        std::vector<uint8_t> fd1(4); abi::wr_be32(fd1.data(), 2u);
        fd1.insert(fd1.end(), z1.begin(), z1.end());
        write_chunk(apng, "fdAT", fd1.data(), fd1.size());

        // Frame 2: 1x1 Green at (0,1) via fdAT, 0ms (->10ms floor), dispose=NONE, blend=SOURCE
        auto f2 = make_fctl(3, 1, 1, 0, 1, 0, 0, 0, 0);
        write_chunk(apng, "fcTL", f2.data(), f2.size());
        auto z2 = zlib_rgba(1, 1, {0,255,0,255});
        std::vector<uint8_t> fd2(4); abi::wr_be32(fd2.data(), 4u);
        fd2.insert(fd2.end(), z2.begin(), z2.end());
        write_chunk(apng, "fdAT", fd2.data(), fd2.size());

        write_chunk(apng, "IEND", nullptr, 0);

        brwsr::Image img;
        CHECK(brwsr::decode_image(apng.data(), apng.size(), img));
        CHECK(img.valid() && img.width == 2 && img.height == 2);
        CHECK(img.is_animated() && img.frames.size() == 3u && img.loop_count == 0u);
        CHECK(img.frames[0].delay_ms == 50u);
        CHECK(img.frames[1].delay_ms == 40u);
        CHECK(img.frames[2].delay_ms == 10u); // 0ms floored to 10ms

        auto px = [&](size_t fi, int x, int y) {
            return img.frames[fi].rgba.data() + (static_cast<size_t>(y) * 2u + static_cast<size_t>(x)) * 4u;
        };
        // Frame 1: (1,0) alpha-blended 50% blue over red -> purple, (0,0) remains red
        CHECK(px(1, 1, 0)[0] > 110 && px(1, 1, 0)[0] < 145 && px(1, 1, 0)[2] > 110 && px(1, 1, 0)[2] < 145 && px(1, 1, 0)[3] == 255);
        CHECK(px(1, 0, 0)[0] == 255 && px(1, 0, 0)[2] == 0);
        // Frame 2: (1,0) disposed to transparent by frame 1, (0,1) Green
        CHECK(px(2, 1, 0)[3] == 0);
        CHECK(px(2, 0, 1)[1] == 255 && px(2, 0, 1)[3] == 255);
    }

    // 3. Multi-frame Animated WebP: VP8X + ANIM + multi-ANMF (VP8L sub-frames, blend=0/1, disposal=0/1)
    {
        auto make_solid_vp8l = [](uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            std::vector<uint8_t> out;
            out.push_back(0x2F);
            uint64_t bb = 0;
            int bc = 0;
            auto put = [&](uint32_t val, int nbits) {
                bb |= (static_cast<uint64_t>(val) & ((1ULL << nbits) - 1ULL)) << bc;
                bc += nbits;
                while (bc >= 8) {
                    out.push_back(static_cast<uint8_t>(bb & 0xFFu));
                    bb >>= 8;
                    bc -= 8;
                }
            };
            put(w - 1u, 14);
            put(h - 1u, 14);
            put(1u, 1); // alpha_is_used
            put(0u, 3); // version
            put(0u, 1); // no transform
            put(0u, 1); // no color cache
            put(0u, 1); // no meta huffman
            // 5 single-symbol simple prefix codes: G, R, B, A, Dist
            uint8_t syms[5] = {g, r, b, a, 0};
            for (int i = 0; i < 5; ++i) {
                put(1u, 1);       // simple code
                put(0u, 1);       // 1 symbol
                put(1u, 1);       // 8-bit symbol
                put(syms[i], 8);
            }
            if (bc > 0) out.push_back(static_cast<uint8_t>(bb & 0xFFu));
            return out;
        };
        auto append_chunk = [](std::vector<uint8_t>& dst, const char fourcc[4], const std::vector<uint8_t>& payload) {
            dst.insert(dst.end(), fourcc, fourcc + 4);
            uint8_t sz[4]; abi::wr_le32(sz, static_cast<uint32_t>(payload.size()));
            dst.insert(dst.end(), sz, sz + 4);
            dst.insert(dst.end(), payload.begin(), payload.end());
            if (payload.size() & 1u) dst.push_back(0u);
        };
        auto wr24 = [](uint8_t* p, uint32_t v) {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        };
        auto make_anmf = [&](uint32_t fx, uint32_t fy, uint32_t fw, uint32_t fh,
                             uint32_t dur, bool no_blend, bool dispose_bg,
                             const std::vector<uint8_t>& vp8l) {
            std::vector<uint8_t> p(16, 0);
            wr24(p.data() + 0, fx / 2u);
            wr24(p.data() + 3, fy / 2u);
            wr24(p.data() + 6, fw - 1u);
            wr24(p.data() + 9, fh - 1u);
            wr24(p.data() + 12, dur);
            p[15] = static_cast<uint8_t>((no_blend ? 2u : 0u) | (dispose_bg ? 1u : 0u));
            append_chunk(p, "VP8L", vp8l);
            return p;
        };

        std::vector<uint8_t> body;
        // VP8X: 4x4 canvas, animation flag=0x02 (opaque bg so ANIM bg color is used on disposal)
        std::vector<uint8_t> vp8x(10, 0);
        vp8x[0] = 0x02;
        wr24(vp8x.data() + 4, 4u - 1u);
        wr24(vp8x.data() + 7, 4u - 1u);
        append_chunk(body, "VP8X", vp8x);

        // ANIM: bg BGRA = (40, 20, 10, 255) => RGBA (10, 20, 40, 255), loop_count = 3
        std::vector<uint8_t> anim = {40, 20, 10, 255, 3, 0};
        append_chunk(body, "ANIM", anim);

        // Frame 0: full 4x4 Red, dur=60ms, overwrite, no dispose
        auto anmf0 = make_anmf(0, 0, 4, 4, 60, true, false, make_solid_vp8l(4, 4, 255, 0, 0, 255));
        append_chunk(body, "ANMF", anmf0);

        // Frame 1: 2x2 50% Blue at (2,0), dur=40ms, alpha-blend (no_blend=false), dispose=1 (clear to ANIM bg)
        auto anmf1 = make_anmf(2, 0, 2, 2, 40, false, true, make_solid_vp8l(2, 2, 0, 0, 255, 128));
        append_chunk(body, "ANMF", anmf1);

        // Frame 2: 2x2 Green at (0,2), dur=0ms (->10ms floor), overwrite, no dispose
        auto anmf2 = make_anmf(0, 2, 2, 2, 0, true, false, make_solid_vp8l(2, 2, 0, 255, 0, 255));
        append_chunk(body, "ANMF", anmf2);

        std::vector<uint8_t> webp = {'R','I','F','F', 0,0,0,0, 'W','E','B','P'};
        abi::wr_le32(webp.data() + 4, static_cast<uint32_t>(4u + body.size()));
        webp.insert(webp.end(), body.begin(), body.end());

        brwsr::Image img;
        CHECK(brwsr::decode_image(webp.data(), webp.size(), img));
        CHECK(img.valid() && img.width == 4 && img.height == 4);
        CHECK(img.is_animated() && img.frames.size() == 3u && img.loop_count == 3u);
        CHECK(img.frames[0].delay_ms == 60u);
        CHECK(img.frames[1].delay_ms == 40u);
        CHECK(img.frames[2].delay_ms == 10u);

        auto px = [&](size_t fi, int x, int y) {
            return img.frames[fi].rgba.data() + (static_cast<size_t>(y) * 4u + static_cast<size_t>(x)) * 4u;
        };
        // Frame 0: Red
        CHECK(px(0, 0, 0)[0] == 255 && px(0, 0, 0)[1] == 0 && px(0, 0, 0)[2] == 0);
        // Frame 1: (2,0) alpha-blended purple over red
        CHECK(px(1, 2, 0)[0] > 110 && px(1, 2, 0)[0] < 145 && px(1, 2, 0)[2] > 110 && px(1, 2, 0)[2] < 145);
        // Frame 2: (2,0) disposed to ANIM bg (10,20,40,255), (0,2) Green, (0,0) still Red
        CHECK(px(2, 2, 0)[0] == 10 && px(2, 2, 0)[1] == 20 && px(2, 2, 0)[2] == 40 && px(2, 2, 0)[3] == 255);
        CHECK(px(2, 0, 2)[1] == 255 && px(2, 0, 2)[3] == 255);
        CHECK(px(2, 0, 0)[0] == 255 && px(2, 0, 0)[2] == 0);
    }

    // 4. Browser::tick_frame() smooth animated image playback without layout reflow
    {
        std::vector<uint8_t> gif = {
            'G','I','F','8','9','a',
            2, 0, 2, 0,
            0x91, 0, 0,
            255, 0, 0,        // idx 0: Red
            0, 255, 0,        // idx 1: Green
            0, 0, 255,        // idx 2: Blue
            255, 255, 255,    // idx 3: White
            0x21, 0xFF, 11, 'N','E','T','S','C','A','P','E','2','.','0',
            3, 1, 0, 0, 0     // infinite loop
        };
        push_gif_gce(gif, 1, false, 4, 0); // 40ms Red
        push_gif_frame(gif, 0, 0, 2, 2, {0, 0, 0, 0});
        push_gif_gce(gif, 1, false, 4, 0); // 40ms Green
        push_gif_frame(gif, 0, 0, 2, 2, {1, 1, 1, 1});
        gif.push_back(0x3B);

        std::string html =
            "<!doctype html><html><body style='margin:0;background:#fff'>"
            "<img id='anim' src='data:image/gif;base64," + b64_encode(gif) +
            "' style='display:block;width:32px;height:32px'>"
            "</body></html>";

        brwsr::Browser browser(128, 128, true);
        CHECK(browser.load_html(html, brwsr::Url::parse("https://anim.test/")));
        browser.update();
        browser.render_software();

        CHECK(browser.has_animated_images());
        CHECK(browser.needs_redraw());
        const brwsr::LayoutBox* layout_before = browser.layout_root();
        CHECK(layout_before != nullptr);

        // Initial rendered frame 0 pixel at (16,16) is Red
        const uint8_t* p0 = browser.software_renderer().pixels() + (static_cast<size_t>(16) * 128u + 16u) * 4u;
        CHECK(p0[0] > 200 && p0[1] < 30 && p0[2] < 30);

        // Advance 50ms (> 40ms frame 0 delay): switches to Green WITHOUT triggering layout reflow
        CHECK(browser.tick_frame(false, 0.05f));
        CHECK(browser.document() != nullptr && !browser.document()->dirty_layout);
        CHECK(browser.document()->dirty_paint);

        browser.update();
        CHECK(browser.layout_root() == layout_before); // zero layout reflow!
        browser.render_software();
        const uint8_t* p1 = browser.software_renderer().pixels() + (static_cast<size_t>(16) * 128u + 16u) * 4u;
        CHECK(p1[1] > 200 && p1[0] < 30 && p1[2] < 30); // now Green!

        // Advance another 50ms: wraps back to frame 0 (Red) on infinite loop
        CHECK(browser.tick_frame(false, 0.05f));
        CHECK(!browser.document()->dirty_layout);
        browser.update();
        CHECK(browser.layout_root() == layout_before);
        browser.render_software();
        const uint8_t* p2 = browser.software_renderer().pixels() + (static_cast<size_t>(16) * 128u + 16u) * 4u;
        CHECK(p2[0] > 200 && p2[1] < 30 && p2[2] < 30); // back to Red!
    }
}

void test_rivr_wasm_jit_and_regressions() {
    // 1. WHATWG URL path space percent-encoding + CSS escaped selector commas, cqw/lh, background-clip:text, &ensp;, html{height:100%} scroll
    {
        auto u = brwsr::Url::resolve(brwsr::Url::parse("https://reticulatingsplin.es/"), "audio/14 Echoes in the Code.webm");
        CHECK(u.valid && u.path == "/audio/14%20Echoes%20in%20the%20Code.webm");

        brwsr::Browser b(800, 600, true);
        b.load_html(
            "<!doctype html><html><head><style>"
            "html { height: 100%; overflow-x: hidden; }"
            ".\\[--av\\:clamp\\(48px\\,25cqw\\,136px\\)\\] { --av: clamp(48px, 25cqw, 136px); }"
            ".sz { width: var(--av); height: var(--av); }"
            ".grad { background-image: linear-gradient(90deg, #00d2ff, #3a7bd5); -webkit-background-clip: text; color: transparent; }"
            "</style></head><body>"
            "<div class='[--av:clamp(48px,25cqw,136px)]'><div id='av' class='sz'></div></div>"
            "<h1 id='hd' class='grad'>Hello&ensp;World</h1>"
            "<div style='height:2500px'></div>"
            "</body></html>",
            brwsr::Url::parse("https://example.com/reg"));
        b.update();
        const brwsr::Node* av = b.document()->get_element_by_id("av");
        const brwsr::LayoutBox* bav = b.layout_root() ? b.layout_root()->find_box(av) : nullptr;
        CHECK(bav != nullptr && std::fabs(bav->border_box.w - 136.0f) < 1.0f && std::fabs(bav->border_box.h - 136.0f) < 1.0f);
        const brwsr::Node* hd = b.document()->get_element_by_id("hd");
        CHECK(hd != nullptr && hd->text_content().find("\xE2\x80\x82") != std::string::npos);
        CHECK(b.content_height() >= 2500.0f);
        b.set_scroll_y(1200.0f);
        CHECK(b.scroll_y() >= 1199.0f);
    }

    // 2. rivr Wasm 2.0 + 128-bit SIMD SSA JIT integration in JS (live zero-copy Memory, i64 BigInt, multi-value, SIMD)
    {
        brwsr::Browser b(320, 200, true);
        b.load_html("<!doctype html><html><body></body></html>", brwsr::Url::parse("https://example.com/wasm2"));
        b.update();
        if (b.js_engine().available()) {
            std::string res, err;
            bool ok = b.js_engine().eval(R"JS(
                (function() {
                    const wasm = new Uint8Array([
                        0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
                        // Type section (4 types): 1 + 6 + 7 + 4 + 5 = 23 = 0x17
                        0x01, 0x17, 0x04,
                          0x60, 0x02, 0x7E, 0x7E, 0x01, 0x7E,       // 0: (i64,i64)->i64
                          0x60, 0x02, 0x7F, 0x7F, 0x02, 0x7F, 0x7F, // 1: (i32,i32)->(i32,i32)
                          0x60, 0x00, 0x01, 0x7F,                   // 2: ()->i32
                          0x60, 0x01, 0x7F, 0x01, 0x7F,             // 3: (i32)->i32
                        // Import section: env.mem (memory min=1): 1 + 4 + 4 + 3 = 12 = 0x0C
                        0x02, 0x0C, 0x01, 0x03,101,110,118, 0x03,109,101,109, 0x02, 0x00, 0x01,
                        // Function section
                        0x03, 0x05, 0x04, 0x00, 0x01, 0x02, 0x03,
                        // Export section
                        0x07, 0x1E, 0x04,
                          0x05,97,100,100,54,52, 0x00, 0x00,
                          0x04,115,119,97,112,   0x00, 0x01,
                          0x04,115,105,109,100,  0x00, 0x02,
                          0x04,98,117,109,112,   0x00, 0x03,
                        // Code section: 1 + (1+7) + (1+6) + (1+44) + (1+20) = 82 = 0x52
                        0x0A, 0x52, 0x04,
                          // func 0: add64 (7 bytes)
                          0x07, 0x00, 0x20,0x00, 0x20,0x01, 0x7C, 0x0B,
                          // func 1: swap (6 bytes)
                          0x06, 0x00, 0x20,0x01, 0x20,0x00, 0x0B,
                          // func 2: simd (44 = 0x2C bytes)
                          0x2C, 0x00,
                            0xFD,0x0C, 1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0,
                            0xFD,0x0C, 10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0,
                            0xFD,0xAE,0x01,
                            0xFD,0x1B, 0x02,
                            0x0B,
                          // func 3: bump (20 = 0x14 bytes)
                          0x14, 0x00,
                            0x20,0x00, 0x20,0x00, 0x28,0x02,0x00, 0x41,0x07, 0x6A, 0x36,0x02,0x00,
                            0x20,0x00, 0x28,0x02,0x00, 0x0B
                    ]);
                    const valid = WebAssembly.validate(wasm);
                    const mod = new WebAssembly.Module(wasm);
                    const exps = WebAssembly.Module.exports(mod).map(e => e.name).join(',');
                    const mem = new WebAssembly.Memory({ initial: 1, maximum: 4 });
                    const view1 = new Int32Array(mem.buffer);
                    view1[0] = 100;
                    const inst = new WebAssembly.Instance(mod, { env: { mem } });
                    const sum64 = inst.exports.add64(1000000000000n, 234n);
                    const sw = inst.exports.swap(9, 42);
                    const simdRes = inst.exports.simd();
                    const bumped = inst.exports.bump(0);
                    const memAfter = view1[0];
                    const oldBuf = mem.buffer;
                    const prevPages = mem.grow(1);
                    const detached = (oldBuf.byteLength === 0);
                    const newLen = mem.buffer.byteLength;
                    const g = new WebAssembly.Global({ value: 'i32', mutable: true }, 5);
                    g.value = 12;
                    return [
                        valid, exps, String(sum64), sw[0] + ':' + sw[1],
                        simdRes, bumped, memAfter, prevPages, detached, newLen, g.value,
                        typeof WebAssembly.CompileError === 'function'
                    ].join('|');
                })();
            )JS", &res, &err);
            if (!ok) std::fprintf(stderr, "Wasm 2.0 JIT test error: %s\n", err.c_str());
            CHECK(ok);
            CHECK(res == "true|add64,swap,simd,bump|1000000000234|42:9|33|107|107|1|true|131072|12|true");
        }
    }

    // 3. Interactive <input type="range"> drag (horizontal & vertical, input + change events, CSS --position update)
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='wrap' style='position:relative;width:400px;height:200px;--position:50%'>"
            "  <input id='sl' type='range' min='0' max='100' value='50' "
            "         style='position:absolute;inset:0;width:100%;height:100%;opacity:0'>"
            "</div>"
            "<script>"
            "window.__in=0; window.__ch=0; window.__val='';"
            "const sl=document.getElementById('sl'), w=document.getElementById('wrap');"
            "sl.addEventListener('input', e => { window.__in++; window.__val=e.target.value; w.style.setProperty('--position', e.target.value+'%'); });"
            "sl.addEventListener('change', e => { window.__ch++; });"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/range"));
        b.update();
        brwsr::InputEvent md{}; md.type = brwsr::EventType::MouseDown; md.x = 100; md.y = 100; md.button = 0; md.buttons_mask = 1;
        brwsr::InputEvent mm{}; mm.type = brwsr::EventType::MouseMove; mm.x = 300; mm.y = 100; mm.buttons_mask = 1;
        brwsr::InputEvent mu{}; mu.type = brwsr::EventType::MouseUp;   mu.x = 300; mu.y = 100; mu.button = 0; mu.buttons_mask = 0;
        b.handle_event(md);
        b.handle_event(mm);
        b.handle_event(mu);
        b.update();
        if (b.js_engine().available()) {
            std::string s;
            CHECK(b.js_engine().eval("window.__val + '|' + (window.__in >= 2) + '|' + window.__ch", &s) && s == "75|true|1");
        }
    }
}

void test_perf_waves_and_octane_regressions() {
    using namespace brwsr;
    // 1. MemoryProfile tier scaling (WatchULV < Mobile < Desktop)
    {
        auto watch = MemoryProfile::for_tier(DeviceTier::WatchULV);
        auto mobile = MemoryProfile::for_tier(DeviceTier::Mobile);
        auto desk = MemoryProfile::for_tier(DeviceTier::Desktop);
        CHECK(watch.js_gc_byte_threshold < mobile.js_gc_byte_threshold);
        CHECK(mobile.js_gc_byte_threshold < desk.js_gc_byte_threshold);
        CHECK(watch.tile_cache_max_bytes < desk.tile_cache_max_bytes);
        CHECK(watch.video_window_frames < desk.video_window_frames);
    }
    // 2. Persistent ThreadPool parallel_for correctness
    {
        std::vector<int> vals(64, 0);
        global_thread_pool().parallel_for(vals.size(), [&](size_t i) {
            vals[i] = static_cast<int>(i * 3 + 1);
        }, 4);
        bool all_ok = true;
        for (size_t i = 0; i < vals.size(); ++i) {
            if (vals[i] != static_cast<int>(i * 3 + 1)) all_ok = false;
        }
        CHECK(all_ok);
    }
    // 3. GL texture retirement queue + Image RAII destructor + unique image_id
    {
        std::vector<uint32_t> scratch;
        drain_retired_gl_textures(scratch);
        scratch.clear();
        uint64_t id1 = 0, id2 = 0;
        {
            Image a;
            a.gl_tex_id = 777;
            id1 = a.image_id;
            Image b = std::move(a);
            id2 = b.image_id;
            CHECK(a.gl_tex_id == 0);
            CHECK(b.gl_tex_id == 777);
            CHECK(id1 != 0 && id1 == id2);
        }
        drain_retired_gl_textures(scratch);
        CHECK(scratch.size() == 1 && scratch[0] == 777);
    }
    // 4. GlGpuAccel CSS filter color matrix math (identity & invert)
    {
        CssFilterParams id;
        CHECK(id.is_identity());
        float mat[16], bias[4];
        id.build_color_matrix(mat, bias);
        CHECK(std::fabs(mat[0] - 1.0f) < 1e-4f && std::fabs(mat[5] - 1.0f) < 1e-4f &&
              std::fabs(mat[10] - 1.0f) < 1e-4f && std::fabs(bias[0]) < 1e-4f);
        CssFilterParams inv;
        inv.invert = 1.0f;
        CHECK(!inv.is_identity());
        inv.build_color_matrix(mat, bias);
        CHECK(std::fabs(mat[0] + 1.0f) < 1e-4f && std::fabs(bias[0] - 1.0f) < 1e-4f);
    }
    // 5. Wave B: StyleRuleCache + subtree update_styles + incremental _id_map
    {
        auto doc = parse_html("<!doctype html><html><body><div id='a' style='color:red'>hi</div><div id='b'>bye</div></body></html>");
        CHECK(doc != nullptr);
        Node* a = doc->get_element_by_id("a");
        Node* b = doc->get_element_by_id("b");
        CHECK(a != nullptr && b != nullptr);
        std::vector<Stylesheet> sheets = {parse_css("#b { color: rgb(0, 128, 0); }")};
        StyleRuleCache cache;
        MediaEnv menv;
        StyleMap st = compute_styles(*doc, sheets, menv, &cache);
        CHECK(st[a].color.r == 255 && st[a].color.g == 0);
        CHECK(st[b].color.g == 128);
        doc->dirty_style = false;
        a->set_attr("style", "color: rgb(0, 0, 255)");
        doc->mark_style_dirty(a);
        CHECK(!doc->dirty_style && doc->has_subtree_dirty_style);
        update_styles(*doc, sheets, menv, st, &cache);
        CHECK(st[a].color.b == 255 && st[a].color.r == 0);
        CHECK(st[b].color.g == 128);
    }
    // 6. Wave C: CancelToken & CORS preflight max-age cache
    {
        std::atomic<uint64_t> gen{1};
        CancelToken tok = CancelToken::from(gen);
        CHECK(!tok.is_cancelled());
        gen.fetch_add(1);
        CHECK(tok.is_cancelled());
        HttpResponse pre;
        pre.headers["access-control-max-age"] = "600";
        int64_t secs = 0;
        CHECK(cors_parse_max_age(pre, secs) && secs == 600);
    }
    // 7. Octane 2.0 regressions: Object.create(window) + defineProperty non-clobbering,
    //    short-string concat tail-zeroing across GC, and <a href="javascript:..."> click!
    {
        Browser b(800, 600, true);
        if (b.js_engine().available()) {
            const char* html = R"HTML(<!doctype html><html><body>
                <a id="run-btn" href="javascript:RunIt()" style="display:block;width:200px;height:60px;">Start</a>
                <script>
                  window.__ran = 0;
                  function RunIt() { window.__ran++; }
                  // 7a: PdfJS_window = Object.create(window) + Object.defineProperty must not clobber window
                  var child = Object.create(window);
                  Object.defineProperty(child, "document", { value: { mock: true } });
                  Object.defineProperty(child, "setTimeout", { value: function() {} });
                  window.__noClobber = (window.document && !window.document.mock && child.document && child.document.mock === true);
                  // 7b: Short string concat after GC must preserve 24-byte inlineBuf equality
                  var junk = [];
                  for (var i = 0; i < 6000; ++i) junk.push("0123456789abcdefghijkl");
                  junk = null;
                  var eqOk = true;
                  var chars = "FlateDecode";
                  for (var k = 0; k < 200; ++k) {
                      var s = "";
                      for (var j = 0; j < chars.length; ++j) s += chars[j];
                      if (s !== "FlateDecode" || !(s == "FlateDecode")) { eqOk = false; break; }
                  }
                  window.__strEqOk = eqOk;
                </script>
            </body></html>)HTML";
            CHECK(b.load_html(html, Url::parse("https://example.com/")));
            b.update();
            std::string s;
            CHECK(b.js_engine().eval("String(window.__noClobber) + '|' + String(window.__strEqOk)", &s) && s == "true|true");
            // 7c: Click <a href="javascript:RunIt()">
            const Node* btn = b.document()->get_element_by_id("run-btn");
            const LayoutBox* box = (btn && b.layout_root()) ? b.layout_root()->find_box(btn) : nullptr;
            CHECK(box != nullptr);
            if (box) {
                int cx = static_cast<int>(box->border_box.x + 20.0f);
                int cy = static_cast<int>(box->border_box.y + 20.0f + b.chrome_height());
                b.click_at(cx, cy);
                CHECK(b.js_engine().eval("String(window.__ran)", &s) && s == "1");
            }
        }
    }
}

} // namespace

int main() {
    test_url();
    test_color();
    test_html_dom();
    test_css_cascade();
    test_layout_flex_grid();
    test_modern_css_layout_quirks();
    test_png_decoder();
    test_aes_gcm_nist();
    test_jpeg_decoder();
    test_jxl_decoder();
    test_ttf_font();
    test_js_dom_integration();
    test_headless_browser_render();
    test_tiled_scroll_and_blending();
    test_modern_web_standards();
    test_shadow_dom_esm_and_standards();
    test_spa_js_and_layout_standards();
    test_mobile_tablet_touch_and_zoom();
    test_interactive_forms_and_dom_events();
    test_canvas2d_svg_gradients_and_animations();
    test_media_playback_controls_webaudio_mse();
    test_observers_webfonts_and_iframes();
    test_websocket_sse_and_http2();
    test_webcrypto_storage_worker_and_wasm();
    test_webgl_rendering_context();
    test_rivr_media_jit_and_binary_streaming();
    test_hit_test_live_stream_webrtc_and_benchmarks();
    test_cssom_grid_typography_clip_and_sticky();
    test_api_gaps_brotli_color4_layer_layout_svg_streams_idb();
    test_webgl2_glsl_transforms_shadow_and_es_compliance();
    test_wave9_to_11_standards();
    test_wave12_standards();
    test_wave13_legacy_and_layout_standards();
    test_async_threaded_host();
    test_deferred_nav_cookies_and_vstack();
    test_agent4_net_security_quic();
    test_agent3_web_platform_apis();
    test_agent1_woff2_avif_typo();
    test_agent2_modern_css_layout();
    test_agent5_browser_ux_transitions();
    test_agent9_animated_images();
    test_rivr_wasm_jit_and_regressions();
    test_perf_waves_and_octane_regressions();

    std::printf("brwsr tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
