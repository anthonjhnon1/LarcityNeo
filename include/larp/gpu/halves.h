// Buffer views a translated program moves 16-bit halves through as unsigned
// integers (shader::emit::HostShader::half_views) (port of larp-gpu
// halves.rs at 06c7b857).
//
// The translation reads and writes such a view through an unsigned handle,
// which an unsigned 16-bit view (the title's R16G16B16A16_UINT and R16_UINT
// buffers) carries as it is. A 16-bit float or signed buffer view at such a
// place is shown to the program as the unsigned format of the same layout
// (`twin`, made in a single slot of the stage's list by draw's table lists);
// the title's own slot keeps the title's format for the programs that read it
// as floats.
//
// draw, the caller, is still the Rust's. Not ported: the counts and their
// report line, which exist only with the `diagnostics` feature.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "larp/core/base.h"
#include "larp/gpu/descriptor.h"

namespace larp::shader::emit {
struct HostShader;
}

namespace larp::gpu::halves {

// `view` as a program that moves halves through it is shown it: a buffer view
// in a 16-bit float or signed format, in the unsigned format of the same
// layout (the same elements, every 16-bit pattern read and stored as it is).
// None for every other view.
[[nodiscard]] std::optional<descriptor::View> twin(const descriptor::View& view);

// What a half place's view is: a 16-bit unsigned view (used as it is: none),
// a view with an unsigned twin (the twin), or another view (none at the place,
// or not a typed buffer view, or of another format: the integers move
// unconverted, where the console would convert them; said once: none).
[[nodiscard]] std::optional<descriptor::View> looked(const descriptor::View* view);

// A translation that moves halves through table places: said once per
// program (at debug).
void translated(std::string_view hash, std::string_view stage, const shader::emit::HostShader& host);

namespace detail {

// D3D12's buffer dimension, in a view description's second word (shader
// resource and unordered access alike) and in a resource description's
// first.
inline constexpr u32 kBuffer = 1;
// The 16-bit unsigned formats, which carry the integers as they are.
inline constexpr u32 kUnsigned[3] = {12, 36, 57};

// The format of `view` if it is a typed buffer view.
[[nodiscard]] std::optional<u32> buffer_format(const descriptor::View& view) noexcept;
// The unsigned integer format with the layout of a 16-bit float or signed
// integer format of one, two or four channels.
[[nodiscard]] std::optional<u32> unsigned_twin(u32 format) noexcept;
// The places as the debug line says them: "[(1, 4), (2, 0)]".
[[nodiscard]] std::string places(const shader::emit::HostShader& host);

}  // namespace detail

}  // namespace larp::gpu::halves
