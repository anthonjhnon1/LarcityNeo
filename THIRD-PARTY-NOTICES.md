# Third-party notices

LarpCity Neo is licensed under GPL-3.0-or-later (see `LICENSE`). It contains, derives from or links the following third-party work. Each keeps its own licence; the notices below are the ones those licences ask to be kept.

## In this source tree

### Zydis and Zycore (`third_party/zydis`)

x86/x86-64 disassembler, vendored unchanged. MIT. Full texts: `third_party/zydis/LICENSE` and `third_party/zydis/dependencies/zycore/LICENSE`.

    Copyright (c) 2014-2024 Florian Bernd
    Copyright (c) 2014-2024 Joel Höner
    Copyright (c) 2018-2024 Florian Bernd   (Zycore)
    Copyright (c) 2018-2024 Joel Höner      (Zycore)

### libopus (`third_party/opus`)

Opus audio codec (Xiph.Org Foundation), version 1.5.2, vendored for `xapu.dll` Opus decoding (`src/formats/opus.cpp`). BSD-3-Clause. Full text: `third_party/opus/COPYING`.

    Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic,
                        Jean-Marc Valin, Timothy B. Terriberry,
                        CSIRO, Gregory Maxwell, Mark Borgerding,
                        Erik de Castro Lopo, Mozilla, Amazon

### Mesa: GFX10 opcode names (`src/shader/gfx10_opcodes.inc`, `tools/gfx10-opcodes.py`)

The opcode name tables are generated from Mesa's `src/amd/compiler/aco_opcodes.py` (tag `mesa-22.3.0`). MIT. The notice is kept at the top of `src/shader/gfx10_opcodes.inc`:

    Copyright (c) 2018 Valve Corporation

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the "Software"),
    to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense,
    and/or sell copies of the Software, and to permit persons to whom the
    Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice (including the next
    paragraph) shall be included in all copies or substantial portions of the
    Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
    THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
    FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
    IN THE SOFTWARE.

### AMD address library (`include/larp/formats/texture.h`, `src/formats/texture.cpp`)

The texture layout code follows AMD's addrlib as shipped in Mesa under `src/amd/addrlib` (`gfx10addrlib.cpp`, `addrlib2.cpp`, `gfx10SwizzlePattern.h`). MIT. The notice is kept in `include/larp/formats/texture.h`:

    Copyright (C) 2007-2026 Advanced Micro Devices, Inc. All rights reserved.
    SPDX-License-Identifier: MIT

    Permission is hereby granted, free of charge, to any person obtaining a
    copy of this software and associated documentation files (the
    "Software"), to deal in the Software without restriction, including
    without limitation the rights to use, copy, modify, merge, publish,
    distribute, sublicense, and/or sell copies of the Software, and to permit
    persons to whom the Software is furnished to do so, subject to the
    following conditions: the above copyright notice and this permission
    notice shall be included in all copies or substantial portions of the
    Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
    EXPRESS OR IMPLIED.

### FFmpeg: WMA Pro decoder (`src/formats/xma.cpp`, `src/formats/xma_tables.inc`)

The XMA decoder follows FFmpeg's `libavcodec/wmaprodec.c`, and its tables are converted from `libavcodec/wmaprodata.h`. FFmpeg is licensed under LGPL-2.1-or-later; this derived code is used here under GPL-3.0-or-later, as that licence permits. FFmpeg: https://ffmpeg.org, copyright the FFmpeg developers; the authors of those two files are named in their headers upstream.

## Linked into `larp.exe` from outside this tree

### LarpCity (`third_party/larp`, a git submodule)

The GPU layer, the shader translator and what they need: https://github.com/larpcity/larp at commit `06c7b8573e2062678a3f8ee3e463ee9abffc2d48`. GPL-3.0-or-later. Its credits (CNF's original `larp`, VIctory by Marvisak and contributors, Darner and contributors, and the LarpCity contributors) are in its README.

### D3D12 Memory Allocator (`third_party/larp/crates/larp-gpu/d3d12ma`)

Vendored by LarpCity and compiled into its GPU layer. MIT, `Copyright (c) 2019-2026 Advanced Micro Devices, Inc. All rights reserved.` Full text: `LICENSE.txt` and `NOTICES.txt` in that folder.

### Other Rust crates

The bridge crate `ffi/larp-gpu-ffi` and LarpCity's crates depend on crates from crates.io (the `windows` crates, `zlib-rs`, `tracing`, `thiserror` and others). The exact versions are in `third_party/larp/Cargo.lock`; each crate's licence text ships in its package (`cargo fetch` puts them in the local registry). They are under MIT, Apache-2.0, Zlib or BSD licences, all compatible with GPL-3.0-or-later.

## Shipped beside `larp.exe` in the release zips, not part of this source

The release zips carry, unchanged from the regular LarpCity packages, the Microsoft Visual C++ runtime DLLs, the Microsoft DirectX 12 Agility SDK runtime (`bin\D3D12`), NVIDIA DLSS libraries (`bin\dlss`) and AMD FidelityFX libraries (`bin\fsr`). They are separate works under their vendors' own redistribution terms and are loaded at run time.
