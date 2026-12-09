// The options the layer offers (settings.rs): every key, text, offset and
// value as in the released Rust build's table (06c7b857; see the header).
#include "larp/game/settings.h"

#include <optional>
#include <span>
#include <string_view>

#include "larp/core/base.h"

namespace larp::game::settings {
namespace {

constexpr Choice c(std::string_view text, double value) noexcept {
  return Choice{.text = text, .value = value};
}

constexpr When NOW = When::now();
constexpr When RESET = When::reset();

constexpr Choice SWITCH[] = {c("off", 0.0), c("on", 1.0)};
/// The title's quality levels (its enum table 0x146D70D18 also has Custom 4
/// and Special 5, which are not offered).
constexpr Choice QUALITY[] = {c("low", 0.0), c("medium", 1.0), c("high", 2.0), c("ultra", 3.0)};

constexpr Choice RESOLUTIONS[] = {
    c("3840x2160", size(3840, 2160)),
    c("5120x1440", size(5120, 1440)),
    c("3440x1440", size(3440, 1440)),
    c("2560x1440", size(2560, 1440)),
    c("1920x1080", size(1920, 1080)),
    c("1664x936", size(1664, 936)),
    c("1280x720", size(1280, 720)),
};
constexpr Choice LANGUAGES[] = {
    c("en", 0.0),    c("de", 1.0),    c("fr", 2.0), c("pl", 3.0),    c("tr", 4.0), c("zh-CN", 5.0),
    c("zh-TW", 6.0), c("es", 7.0),    c("pt-BR", 8.0), c("ru", 9.0), c("it", 10.0),
};
constexpr Choice HUD_PLACEMENTS[] = {c("centered", 0.0), c("screen edges", 1.0)};
constexpr Choice HUD_SCALES[] = {c("50%", 0.5), c("75%", 0.75), c("100%", 1.0), c("125%", 1.25),
                                 c("150%", 1.5)};
constexpr Choice EXPOSURES[] = {
    c("-2.0", -2.0),  c("-1.5", -1.5), c("-1.0", -1.0),  c("-0.75", -0.75), c("-0.5", -0.5),
    c("-0.25", -0.25), c("0.0", 0.0),  c("+0.25", 0.25), c("+0.5", 0.5),    c("+0.75", 0.75),
    c("+1.0", 1.0),   c("+1.5", 1.5),  c("+2.0", 2.0),
};
constexpr Choice OFF_ON[] = {c("off", 0.0), c("on", 1.0)};
constexpr Choice FRAME_RATES[] = {c("30", 30.0), c("40", 40.0), c("60", 60.0)};
// The frame-rate cap's own choices. The AMD flavor (core/flavor.h) has the AMD line's (settings.rs at
// 15c6efcd): 120 and 240 too, which its layer's frame clock follows (frame::setting_rate).
#if defined(LARP_FLAVOR_AMD)
constexpr Choice FRAME_RATE_CAPS[] = {c("30", 30.0), c("40", 40.0), c("60", 60.0), c("120", 120.0), c("240", 240.0)};
#else
constexpr auto& FRAME_RATE_CAPS = FRAME_RATES;
#endif
constexpr Choice UPSCALERS[] = {c("off", 0.0), c("dlss", 1.0), c("fsr", 2.0), c("dittosr", 3.0)};
constexpr Choice UPSCALER_MODES[] = {
    c("native", 1.0),
    c("ultra quality", 0.77),
    c("quality", 2.0 / 3.0),
    c("balanced", 0.58),
    c("performance", 0.5),
    c("ultra performance", 1.0 / 3.0),
};
constexpr Choice SHARPENINGS[] = {
    c("off", 0.0),
    c("0.1", 0.1),
    c("0.2", 0.2),
    c("0.3", 0.3),
    c("0.4", 0.4),
    c("0.5", 0.5),
    c("0.6", 0.6),
    c("0.7", 0.7),
    c("0.8", 0.8),
    c("0.9", 0.9),
    c("1", 1.0),
};
constexpr Choice FRAME_GENERATIONS[] = {c("off", 0.0), c("2x", 1.0), c("3x", 2.0),
                                        c("4x", 3.0),  c("5x", 4.0), c("6x", 5.0)};
constexpr Choice FRAME_GENERATORS[] = {c("dlss", 1.0), c("fsr", 2.0), c("mvfg", 3.0), c("ditto", 4.0)};
constexpr Choice REFLEX_MODES[] = {c("off", 0.0), c("on", 1.0), c("boost", 2.0)};
constexpr Choice TEXTURE_DETAILS[] = {c("full", 0.0), c("1 level down", 1.0),
                                      c("2 levels down", 2.0)};
constexpr Choice SCALING_MODES[] = {
    c("1/1", 0.0),
    c("1/2", 1.0),
    c("2/3", 2.0),
    c("3/4", 3.0),
    c("4/5", 4.0),
    c("5/6", 5.0),
    c("7/8", 6.0),
    c("9/10", 7.0),
    c("11/12", 8.0),
    c("14/15", 9.0),
    c("29/30", 10.0),
};
constexpr Choice TAA_LEVELS[] = {c("0", 0.0), c("1", 1.0), c("2", 2.0)};
constexpr Choice MOTION_BLUR_LIMITS[] = {c("4", 4.0),   c("8", 8.0),   c("12", 12.0),
                                         c("16", 16.0), c("24", 24.0), c("32", 32.0)};
constexpr Choice MOTION_BLUR_SCALES[] = {c("0.25", 0.25), c("0.5", 0.5), c("0.75", 0.75),
                                         c("1", 1.0),     c("1.5", 1.5), c("2", 2.0)};
constexpr Choice GAMMAS[] = {
    c("0", 0.0),   c("1", 1.0),   c("2", 2.0),   c("3", 3.0),   c("4", 4.0),   c("5", 5.0),
    c("6", 6.0),   c("7", 7.0),   c("8", 8.0),   c("9", 9.0),   c("10", 10.0), c("11", 11.0),
    c("12", 12.0), c("13", 13.0), c("14", 14.0), c("15", 15.0), c("16", 16.0), c("17", 17.0),
    c("18", 18.0), c("19", 19.0), c("20", 20.0), c("21", 21.0), c("22", 22.0), c("23", 23.0),
    c("24", 24.0), c("25", 25.0), c("26", 26.0), c("27", 27.0), c("28", 28.0), c("29", 29.0),
    c("30", 30.0),
};
constexpr Choice SYNC_INTERVALS[] = {c("1", 1.0), c("2", 2.0), c("3", 3.0), c("4", 4.0)};

// The untested page's lists.
constexpr Choice ZERO_TO_3[] = {c("0", 0.0), c("1", 1.0), c("2", 2.0), c("3", 3.0)};
constexpr Choice ZERO_TO_4[] = {c("0", 0.0), c("1", 1.0), c("2", 2.0), c("3", 3.0), c("4", 4.0)};
constexpr Choice DISTANCE_SCALES[] = {c("0.25", 0.25), c("0.5", 0.5), c("0.75", 0.75), c("1", 1.0),
                                      c("1.5", 1.5),   c("2", 2.0),   c("4", 4.0)};
constexpr Choice MAT_HIGH_SCALES[] = {c("0.0625", 0.0625), c("0.125", 0.125), c("0.1875", 0.1875),
                                      c("0.25", 0.25),     c("0.375", 0.375), c("0.5", 0.5),
                                      c("1", 1.0)};
constexpr Choice MAT_MED_SCALES[] = {c("0.125", 0.125), c("0.25", 0.25), c("0.375", 0.375),
                                     c("0.5", 0.5),     c("0.75", 0.75), c("1", 1.0),
                                     c("2", 2.0)};
constexpr Choice LOD_SCALES[] = {c("0.5", 0.5), c("1", 1.0), c("1.5", 1.5), c("2", 2.0),
                                 c("3", 3.0),   c("4", 4.0), c("8", 8.0)};
constexpr Choice SLOD1_SCALES[] = {c("1", 1.0), c("2", 2.0), c("3", 3.0), c("4", 4.0),
                                   c("6", 6.0), c("8", 8.0), c("16", 16.0)};
constexpr Choice SLOD2_SCALES[] = {c("2", 2.0),   c("4", 4.0),   c("6", 6.0), c("8", 8.0),
                                   c("12", 12.0), c("16", 16.0), c("32", 32.0)};
constexpr Choice SLOD3_SCALES[] = {c("4", 4.0),   c("8", 8.0),   c("12", 12.0), c("16", 16.0),
                                   c("24", 24.0), c("32", 32.0), c("64", 64.0)};
constexpr Choice SLOD4_SCALES[] = {c("8", 8.0),   c("16", 16.0), c("24", 24.0), c("32", 32.0),
                                   c("48", 48.0), c("64", 64.0), c("128", 128.0)};
constexpr Choice SMALL_CULLS[] = {c("0", 0.0), c("0.5", 0.5), c("1", 1.0), c("2", 2.0),
                                  c("4", 4.0)};
constexpr Choice TEX_UPGRADES[] = {c("1", 1.0),   c("2", 2.0),   c("5", 5.0),
                                   c("10", 10.0), c("20", 20.0), c("40", 40.0)};
constexpr Choice SHARPEN_INTENSITIES[] = {c("0", 0.0), c("0.25", 0.25), c("0.5", 0.5),
                                          c("0.75", 0.75), c("1", 1.0), c("1.25", 1.25),
                                          c("1.5", 1.5), c("2", 2.0)};
constexpr Choice SSRO_SAMPLES[] = {c("1", 1.0), c("2", 2.0), c("4", 4.0), c("8", 8.0)};
constexpr Choice VEHICLE_LOD_BIASES[] = {c("-1", -1.0), c("-0.5", -0.5), c("0", 0.0),
                                         c("0.5", 0.5), c("1", 1.0)};
constexpr Choice VEHICLE_HD_COUNTS[] = {c("0", 0.0), c("1", 1.0), c("2", 2.0), c("3", 3.0),
                                        c("4", 4.0), c("6", 6.0), c("8", 8.0)};
constexpr Choice REFLECTION_WIDTHS[] = {c("256", 256.0), c("512", 512.0), c("1024", 1024.0),
                                        c("2048", 2048.0)};
constexpr Choice REFLECTION_HEIGHTS[] = {c("128", 128.0), c("256", 256.0), c("512", 512.0),
                                         c("1024", 1024.0)};
constexpr Choice MIP_BIASES[] = {c("-2", -2.0), c("-1", -1.0), c("-0.5", -0.5),
                                 c("0", 0.0),   c("0.5", 0.5), c("1", 1.0)};

constexpr Target field(usize at, Kind kind) noexcept { return Target::field(at, kind); }

constexpr Setting untested(std::string_view key, std::string_view label, std::string_view about,
                           usize at, Kind kind, std::span<const Choice> choices,
                           When when) noexcept {
  return Setting{.key = key,
                 .page = Page::Untested,
                 .label = label,
                 .about = about,
                 .target = field(at, kind),
                 .choices = choices,
                 .when = when,
                 .env = std::nullopt};
}

constexpr Setting ALL[] = {
    Setting{
        .key = "language",
        .page = Page::Picture,
        .label = "Language",
        .about = "Display language for the menu, performance overlay and advisor. Takes effect immediately.",
        .target = Target::language(),
        .choices = LANGUAGES,
        .when = NOW,
        .env = std::string_view("LARP_LANGUAGE"),
    },
    Setting{
        .key = "resolution",
        .page = Page::Picture,
        .label = "Resolution",
        .about = "Output size the title renders at: its window, its back buffers and the targets sized from the output (the render size is a part of it).",
        // video.resolutionFullscreen: frame_settings_fill_device_cfg copies
        // it into the device config and takes the mode of that size from
        // the title's own fixed list (these five sizes; one not in it
        // becomes a listed one there, while the frame resets take the
        // setting as it is). rdev_init makes the window and the back
        // buffers at the config's size, once; nothing makes the back
        // buffers again for a changed size.
        .target = Target::output_size(0x654, 0x658),
        .choices = RESOLUTIONS,
        .when = When::start("the title makes its window and back buffers at this size once, at start"),
        .env = std::string_view("LARP_RESOLUTION"),
    },
    Setting{
        .key = "frame_rate",
        .page = Page::Picture,
        .label = "Frame-rate cap",
        .about = "Frames a second the title aims for: the frame interval it asks for and the least step of its game clock.",
        // video.frameRateLimit: frame_settings_apply_display_q makes the
        // target interval and the game timer's least step from it at every
        // apply.
        .target = field(0x660, Kind::U32),
        .choices = FRAME_RATE_CAPS,
        .when = NOW,
        .env = std::string_view("LARP_FRAME_RATE"),
    },
    Setting{
        .key = "upscaler",
        .page = Page::Picture,
        .label = "Upscaler",
        .about = "What upscales the picture: NVIDIA DLSS, AMD FSR (FSR 4 on the AMD cards that have it, else FSR 3.1) or DittoSR (its folder dittosr beside larp.exe, or LARP_DITTOSR_PATH), in place of the title's own, which renders at two thirds of the output size (off).",
        .target = Target::upscaler(),
        .choices = UPSCALERS,
        .when = RESET,
        .env = std::string_view("LARP_UPSCALER"),
    },
    Setting{
        .key = "upscaler_mode",
        .page = Page::Picture,
        .label = "Upscaler mode",
        .about = "Render size while DLSS, FSR or DittoSR upscales, each side as a part of the output's: native 1 (anti-aliasing alone), ultra quality 0.77, quality 0.667, balanced 0.58, performance 0.5, ultra performance 0.333, to the nearest multiple of 16 pixels.",
        .target = Target::upscaler_scale(),
        .choices = UPSCALER_MODES,
        .when = RESET,
        .env = std::string_view("LARP_UPSCALER_SCALE"),
    },
    Setting{
        .key = "upscaler_sharpening",
        .page = Page::Picture,
        .label = "Upscaler sharpening",
        .about = "Sharpening of the upscaled picture: FSR's own under FSR, NVIDIA Image Scaling's under DLSS, none with the title's own upscaler. DittoSR sharpens by its own dittosr.ini (sharpness). The title's own sharpening never runs with an upscaler.",
        .target = Target::sharpening(),
        .choices = SHARPENINGS,
        .when = NOW,
        .env = std::string_view("LARP_SHARPENING"),
    },
    Setting{
        .key = "hud_placement",
        .page = Page::Picture,
        .label = "HUD placement",
        .about = "Experimental radar placement on native ultrawide output.",
        .target = Target::hud_placement(),
        .choices = HUD_PLACEMENTS,
        .when = NOW,
        .env = std::string_view("LARP_HUD_PLACEMENT"),
    },
    Setting{
        .key = "hud_scale",
        .page = Page::Picture,
        .label = "HUD scale",
        .about = "Experimental radar size, anchored at the bottom left.",
        .target = Target::hud_scale(),
        .choices = HUD_SCALES,
        .when = NOW,
        .env = std::string_view("LARP_HUD_SCALE"),
    },
    Setting{
        .key = "exposure",
        .page = Page::Picture,
        .label = "Exposure (EV)",
        .about = "Live brightness offset in EV for the finished picture (-2.0 to +2.0 EV). Works immediately without restarting.",
        .target = Target::exposure(),
        .choices = EXPOSURES,
        .when = NOW,
        .env = std::string_view("LARP_EXPOSURE"),
    },
    Setting{
        .key = "frame_generation",
        .page = Page::Picture,
        .label = "Frame generation",
        .about = "Pictures generated between the title's frames: one to five to each (2x to 6x; FSR and DittoSR make one). Needs DLSS, FSR or DittoSR upscaling.",
        .target = Target::frame_generation(),
        .choices = FRAME_GENERATIONS,
        .when = NOW,
        .env = std::string_view("LARP_FRAME_GENERATION"),
    },
    Setting{
        .key = "frame_generator",
        .page = Page::Picture,
        .label = "Frame generator",
        .about = "What generates the pictures between the title's frames: NVIDIA DLSS frame generation, AMD FSR's, MVFG, the layer's own (any card, up to 6x), or DittoSR's (its ini's frame_gen=1). Each works with each upscaler.",
        .target = Target::frame_generator(),
        .choices = FRAME_GENERATORS,
        .when = NOW,
        .env = std::string_view("LARP_FRAME_GENERATOR"),
    },
    Setting{
        .key = "reflex",
        .page = Page::Picture,
        .label = "NVIDIA Reflex",
        .about = "The driver starts each frame's game tick as late as the card can take the frame, so what the pad does shows sooner. Boost also holds the card at its highest clock. NVIDIA cards.",
        .target = Target::reflex(),
        .choices = REFLEX_MODES,
        .when = NOW,
        .env = std::string_view("LARP_REFLEX"),
    },
#if defined(LARP_FLAVOR_AMD)
    // The AMD line's option (settings.rs at 15c6efcd), after Reflex as there.
    Setting{
        .key = "antilag2",
        .page = Page::Picture,
        .label = "AMD Anti-Lag 2",
        .about = "The driver starts each frame's game tick as late as the card can take the frame, so what the pad does shows sooner. AMD cards. Off by itself while frame generation runs.",
        .target = Target::antilag2(),
        .choices = OFF_ON,
        .when = NOW,
        .env = std::string_view("LARP_ANTILAG2"),
    },
#endif
    Setting{
        .key = "menyoo",
        .page = Page::Picture,
        .label = "Menyoo trainer",
        .about = "Load the optional Menyoo trainer at the next start.",
        .target = Target{.tag = Target::Tag::Menyoo},
        .choices = OFF_ON,
        .when = When::start("Menyoo loads once per process"),
    },
    Setting{
        .key = "texture_detail",
        .page = Page::Picture,
        .label = "Texture detail",
        .about = "Streamed textures one or two levels coarser than the title asks for, at every distance: each level down takes about three quarters off the nearest textures' memory on the card. For a card whose memory fills (the VRAM row of the panel, F9).",
        .target = Target::texture_detail(),
        .choices = TEXTURE_DETAILS,
        .when = NOW,
        .env = std::string_view("LARP_TEXTURE_DETAIL"),
    },
    Setting{
        .key = "nvapi_cvv",
        .page = Page::Picture,
        .label = "NVAPI CPU-Visible VRAM (CVV)",
        .about = "Opt-in NVIDIA NVAPI CPU-visible VRAM for NVIDIA GPUs with Resizable BAR / expanded BAR1 (> 256 MiB) when D3D12 GPU_UPLOAD is unavailable (e.g. RTX 20 Turing or Windows 10 / pre-24H2 RTX 30/40/50). Off by default; takes effect on next start.",
        .target = Target::nvapi_cvv(),
        .choices = SWITCH,
        .when = When::start("host GPU upload buffers are chosen once at device startup"),
        .env = std::string_view("LARP_CVV"),
    },
    Setting{
        .key = "first_person",
        .page = Page::Picture,
        .label = "First-person view",
        .about = "The view from the character's eyes, on foot and driving (the title has it, no control of its reaches it). F7 switches it too. Game build 1.0.2.1 only.",
        .target = Target::first_person(),
        .choices = SWITCH,
        .when = NOW,
        .env = std::string_view("LARP_FIRST_PERSON"),
    },
    Setting{
        .key = "scaling_mode",
        .page = Page::Picture,
        .label = "Render scale (title's)",
        .about = "The title's own render size as a part of the output size; while DLSS or FSR upscales its size is used instead.",
        // advancedGraphics.scalingMode: frame_render_ratio_by_mode_q.
        .target = field(0x594, Kind::I32),
        .choices = SCALING_MODES,
        .when = RESET,
        .env = std::nullopt,
    },
    Setting{
        .key = "taa",
        .page = Page::Picture,
        .label = "Temporal anti-aliasing",
        .about = "The title's temporal anti-aliasing: 0 turns it off, above 0 on. Under DLSS, FSR and DittoSR the title already runs its FidelityFX path instead of its own TAA2 pass, so leave it at default (the title's own value).",
        // graphics.taa: frame_settings_apply_sharpen_taa_fsr (> 0, == 1).
        .target = field(0x4CC, Kind::I32),
        .choices = TAA_LEVELS,
        .when = RESET,
        .env = std::nullopt,
    },
    Setting{
        .key = "motion_blur",
        .page = Page::Picture,
        .label = "Motion blur",
        .about = "The title's motion blur.",
        // advancedGraphics.motionBlur: frame_settings_apply_motion_blur.
        .target = field(0x56C, Kind::Bool),
        .choices = SWITCH,
        .when = RESET,
        .env = std::nullopt,
    },
    Setting{
        .key = "motion_blur_limit",
        .page = Page::Picture,
        .label = "Motion blur limit",
        .about = "Longest blur, the limit of the motion blur's length (the title's default is 16).",
        // advancedGraphics.motionBlurLimit: read every frame by
        // frame_settings_apply_motion_blur.
        .target = field(0x570, Kind::F32),
        .choices = MOTION_BLUR_LIMITS,
        .when = NOW,
        .env = std::nullopt,
    },
    Setting{
        .key = "motion_blur_scale",
        .page = Page::Picture,
        .label = "Motion blur scale",
        .about = "Strength of the motion blur, a factor on its length (the title's default is 1).",
        .target = field(0x574, Kind::F32),
        .choices = MOTION_BLUR_SCALES,
        .when = NOW,
        .env = std::nullopt,
    },
    Setting{
        .key = "gamma",
        .page = Page::Picture,
        .label = "Gamma",
        .about = "The picture's gamma, 2.4 at the title's default of 15 (gamma x 0.0533 + 1.6).",
        // graphics.gamma: frame_render_settings_init_q at the renderer's
        // start, and frame_settings_listener_gamma_q, a listener of the
        // settings manager's, at every apply that changes it.
        .target = field(0x490, Kind::U32),
        .choices = GAMMAS,
        .when = NOW,
        .env = std::nullopt,
    },
    Setting{
        .key = "sync_interval",
        .page = Page::Picture,
        .label = "Sync interval",
        .about = "Display refreshes a frame; it sets the frame rate only while the frame-rate cap is 0.",
        // video.vSync: frame_settings_target_fps.
        .target = field(0x664, Kind::U32),
        .choices = SYNC_INTERVALS,
        .when = RESET,
        .env = std::nullopt,
    },
    untested("desired_fps", "Desired frame rate", "A frame rate the title keeps beside the cap; no reader of it was found.", 0x49c, Kind::U32, FRAME_RATES, NOW),
    untested("directional_shadow_quality", "Sun shadow quality", "Quality of the sun's shadows.", 0x4a0, Kind::I32, QUALITY, RESET),
    untested("global_illumination_quality", "Global illumination quality", "Quality of the global illumination.", 0x4a8, Kind::I32, QUALITY, RESET),
    untested("graphics_quality_preset", "Graphics quality preset", "The title's graphics preset number; no reader of it was found.", 0x4ac, Kind::F32, ZERO_TO_3, NOW),
    untested("lighting_quality", "Lighting quality", "Quality of the lighting.", 0x4b4, Kind::I32, QUALITY, NOW),
    untested("local_shadow_quality", "Local shadow quality", "Quality of the shadows of local lights.", 0x4b8, Kind::I32, QUALITY, RESET),
    untested("mirror_quality", "Mirror quality", "Quality of mirror reflections.", 0x4bc, Kind::I32, QUALITY, RESET),
    untested("particle_quality", "Particle quality", "Quality of particles.", 0x4c0, Kind::I32, QUALITY, NOW),
    untested("reflection_quality", "Reflection quality", "Quality of reflections.", 0x4c4, Kind::I32, QUALITY, RESET),
    untested("subsurface_scatter_quality", "Subsurface scattering", "Quality of subsurface scattering (skin and the like).", 0x4c8, Kind::I32, QUALITY, RESET),
    untested("tessellation", "Tessellation", "Tessellation level.", 0x4d0, Kind::I32, QUALITY, NOW),
    untested("texture_quality", "Texture quality", "Texture quality; no reader of it was found.", 0x4d4, Kind::I32, QUALITY, NOW),
    untested("volumetrics_quality", "Volumetrics quality", "Quality of volumetric effects (fog, light shafts).", 0x4d8, Kind::I32, QUALITY, NOW),
    untested("water_quality", "Water quality", "Quality of water.", 0x4dc, Kind::I32, QUALITY, NOW),
    untested("async_compute_enabled", "Asynchronous compute", "Lets the title run work on its asynchronous compute queue.", 0x4f0, Kind::Bool, SWITCH, NOW),
    untested("alpha_transmission", "Light through thin surfaces", "Quality of light through thin surfaces (leaves, cloth).", 0x4f4, Kind::I32, QUALITY, NOW),
    untested("bvh_quality", "Ray-tracing structure quality", "Quality of the ray-tracing structures.", 0x4f8, Kind::I32, QUALITY, NOW),
    untested("damage_models_enabled", "Damage models", "Damage models of vehicles and objects.", 0x4fc, Kind::Bool, SWITCH, NOW),
    untested("decal_quality", "Decal quality", "Quality of decals.", 0x500, Kind::I32, QUALITY, NOW),
    untested("decoration_texture_shift", "Decoration texture shift", "Resolution of decoration textures, as a power-of-two shift down.", 0x504, Kind::I32, ZERO_TO_3, RESET),
    untested("deepsurface_quality", "Deep surface quality", "Quality of deep surfaces (snow, mud, sand that deforms).", 0x508, Kind::I32, QUALITY, RESET),
    untested("directional_screen_space_shadow_quality", "Sun screen-space shadows", "Quality of the sun's screen-space shadows.", 0x50c, Kind::F32, ZERO_TO_3, NOW),
    untested("fur_display_quality", "Fur display quality", "Quality of fur.", 0x514, Kind::I32, QUALITY, NOW),
    untested("grass_lod", "Grass detail distance", "Distance scale of grass detail.", 0x518, Kind::F32, DISTANCE_SCALES, NOW),
    untested("hair_gpu_memory_budget", "Hair memory budget", "Memory budget of hair on the card.", 0x51c, Kind::I32, QUALITY, NOW),
    untested("hair_simulation_quality", "Hair simulation quality", "Quality of the hair simulation.", 0x520, Kind::I32, QUALITY, NOW),
    untested("object_detail_distance", "Object detail distance", "Distance scale of object detail.", 0x524, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_all", "Texture distance, all", "Texture detail distance scale, all textures.", 0x528, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_high_mat", "Texture distance, high mat.", "Texture detail distance scale, high-detail materials.", 0x52c, Kind::F32, MAT_HIGH_SCALES, NOW),
    untested("texture_distance_medium_mat", "Texture distance, medium mat.", "Texture detail distance scale, medium-detail materials.", 0x530, Kind::F32, MAT_MED_SCALES, NOW),
    untested("texture_distance_low_mat", "Texture distance, low mat.", "Texture detail distance scale, low-detail materials.", 0x534, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_buildings", "Texture distance, buildings", "Texture detail distance scale, buildings.", 0x538, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_objects", "Texture distance, objects", "Texture detail distance scale, objects.", 0x53c, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_hd_models", "Texture distance, HD models", "Texture detail distance scale, high-detail models.", 0x540, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_lone_hd", "Texture distance, lone HD", "Texture detail distance scale, high-detail models without a parent.", 0x544, Kind::F32, DISTANCE_SCALES, NOW),
    untested("texture_distance_distant", "Texture distance, distant", "Texture detail distance scale, distant models.", 0x548, Kind::F32, LOD_SCALES, NOW),
    untested("texture_distance_far_1", "Texture distance, far 1", "Texture detail distance scale, far models, level 1.", 0x54c, Kind::F32, SLOD1_SCALES, NOW),
    untested("texture_distance_far_2", "Texture distance, far 2", "Texture detail distance scale, far models, level 2.", 0x550, Kind::F32, SLOD2_SCALES, NOW),
    untested("texture_distance_far_3", "Texture distance, far 3", "Texture detail distance scale, far models, level 3.", 0x554, Kind::F32, SLOD3_SCALES, NOW),
    untested("texture_distance_far_4", "Texture distance, far 4", "Texture detail distance scale, far models, level 4.", 0x558, Kind::F32, SLOD4_SCALES, NOW),
    untested("small_cull_threshold", "Small object cull size", "Size under which small objects are not drawn.", 0x55c, Kind::F32, SMALL_CULLS, NOW),
    untested("texture_upgrades_a_frame", "Texture upgrades a frame", "Texture detail upgrades the streamer makes a frame at most.", 0x560, Kind::I32, TEX_UPGRADES, NOW),
    untested("texture_streaming_quality", "Texture streaming quality", "Quality of texture streaming.", 0x564, Kind::I32, QUALITY, NOW),
    untested("lens_flares_screen_res_div_exponent", "Lens flare resolution shift", "Resolution of lens flares, as a power-of-two division of the screen.", 0x568, Kind::I32, ZERO_TO_4, NOW),
    untested("people_texture_limit", "People texture limit", "Highest texture quality of people.", 0x57c, Kind::I32, QUALITY, NOW),
    untested("people_props_texture_limit", "People props texture limit", "Highest texture quality of people's props.", 0x580, Kind::I32, QUALITY, NOW),
    untested("pom_quality", "Parallax occlusion quality", "Quality of parallax occlusion mapping.", 0x584, Kind::I32, QUALITY, NOW),
    untested("rt_directional_shadows", "Ray-traced sun shadows", "Ray-traced shadows of the sun.", 0x588, Kind::I32, QUALITY, NOW),
    untested("rt_local_shadows", "Ray-traced local shadows", "Ray-traced shadows of local lights.", 0x58c, Kind::I32, QUALITY, NOW),
    untested("rt_lod_light_shadows", "Ray-traced distant lights", "Ray-traced shadows of distant lights.", 0x590, Kind::Bool, SWITCH, NOW),
    untested("rt_dynamic_shadows", "Ray-traced moving shadows", "Ray-traced shadows of moving objects.", 0x591, Kind::Bool, SWITCH, NOW),
    untested("shadow_alpha_shadow_quality", "See-through shadow quality", "Quality of shadows of see-through surfaces.", 0x59c, Kind::I32, QUALITY, NOW),
    untested("shadow_alpha_tinted_shadows", "Tinted see-through shadows", "Tinted shadows of see-through surfaces.", 0x5a0, Kind::Bool, SWITCH, NOW),
    untested("shadow_grass_shadows", "Grass shadows", "Quality of grass shadows.", 0x5a4, Kind::I32, QUALITY, NOW),
    untested("shadow_long_shadows", "Long shadows", "Long shadows.", 0x5a8, Kind::Bool, SWITCH, NOW),
    untested("shadow_particle_shadows", "Particle shadows", "Shadows of particles.", 0x5a9, Kind::Bool, SWITCH, NOW),
    untested("shadow_soft_shadows", "Soft shadows", "Soft shadows.", 0x5ac, Kind::I32, QUALITY, RESET),
    untested("sharpen_intensity", "Sharpening strength (adv.)", "A second sharpening strength, of the advanced part; no reader of it was found.", 0x5b4, Kind::F32, SHARPEN_INTENSITIES, NOW),
    untested("ssro_sample_count", "Screen-space samples", "Samples of the screen-space reflection and occlusion.", 0x5b8, Kind::I32, SSRO_SAMPLES, NOW),
    untested("transfer_queues_enabled", "Transfer queues", "Lets the title use its transfer queues.", 0x5c4, Kind::Bool, SWITCH, NOW),
    untested("tree_quality", "Tree quality", "Quality of trees.", 0x5c8, Kind::I32, QUALITY, NOW),
    untested("tree_tessellation_enabled", "Tree tessellation", "Tessellation of trees.", 0x5cc, Kind::Bool, SWITCH, NOW),
    untested("imposter_quality", "Imposter quality", "Quality of imposters (flat stand-ins for distant objects).", 0x5d0, Kind::I32, QUALITY, NOW),
    untested("vehicle_lod_bias", "Vehicle detail bias", "Detail bias of vehicles.", 0x5d4, Kind::F32, VEHICLE_LOD_BIASES, NOW),
    untested("vehicle_texture_limit", "Vehicle texture limit", "Highest texture quality of vehicles.", 0x5d8, Kind::I32, QUALITY, NOW),
    untested("vehicle_hd_count", "High-detail vehicles", "Vehicles in high detail at once.", 0x5dc, Kind::I32, VEHICLE_HD_COUNTS, NOW),
    untested("volumetrics_lighting_quality", "Volumetric lighting quality", "Quality of the lighting of volumetric effects.", 0x5e0, Kind::I32, QUALITY, RESET),
    untested("volumetrics_raymarch_resolution_unclamped", "Volumetric full resolution", "Ray marching of volumetric effects at an unclamped resolution.", 0x5e8, Kind::Bool, SWITCH, RESET),
    untested("water_lighting_quality", "Water lighting quality", "Quality of the lighting of water.", 0x5ec, Kind::I32, QUALITY, RESET),
    untested("water_reflection_res_x", "Water reflection width", "Width of the water reflection.", 0x5f0, Kind::I32, REFLECTION_WIDTHS, NOW),
    untested("water_reflection_res_y", "Water reflection height", "Height of the water reflection.", 0x5f4, Kind::I32, REFLECTION_HEIGHTS, NOW),
    untested("water_reflection_ssr", "Water screen-space reflection", "Screen-space reflections on water.", 0x5f8, Kind::Bool, SWITCH, NOW),
    untested("water_simulation_quality", "Water simulation quality", "Quality of the water simulation.", 0x604, Kind::I32, QUALITY, RESET),
    untested("water_surface_wave_sim_quality", "Water wave simulation", "Quality of the water surface wave simulation.", 0x608, Kind::I32, QUALITY, NOW),
    untested("water_tessellation_quality", "Water tessellation", "Tessellation of water.", 0x60c, Kind::I32, QUALITY, NOW),
    untested("weapon_texture_limit", "Weapon texture limit", "Highest texture quality of weapons.", 0x610, Kind::I32, QUALITY, NOW),
    untested("world_height_shadow_quality", "Height-map shadow quality", "Quality of the world height-map shadows.", 0x614, Kind::F32, ZERO_TO_3, NOW),
    untested("map_msaa", "Map multisampling", "Multisampling of the map.", 0x618, Kind::Bool, SWITCH, NOW),
    untested("vrs_enabled", "Variable-rate shading", "Variable-rate shading.", 0x619, Kind::Bool, SWITCH, NOW),
    untested("timecycle_quality", "Time-of-day quality", "Quality of the time-of-day effects.", 0x61c, Kind::I32, QUALITY, NOW),
    untested("texture_level_bias", "Texture level bias", "Texture level bias added by hand (below 0 sharper, above 0 blurrier).", 0x620, Kind::F32, MIP_BIASES, NOW),
};

/// A renamed key leads to an option, and its old key is no option.
constexpr bool renamed_keys_lead_to_options() noexcept {
  for (const RenamedKey& r : RENAMED_KEYS) {
    bool found = false;
    for (const Setting& s : ALL) {
      if (s.key == r.old_key) return false;
      found = found || s.key == r.key;
    }
    if (!found) return false;
  }
  return true;
}
static_assert(renamed_keys_lead_to_options());

}  // namespace

constinit const std::span<const Setting> SETTINGS{ALL};

}  // namespace larp::game::settings
