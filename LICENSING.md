# Licensing

Copyright © 2026 The Nimbus Project

The Nimbus Project licenses the original Nimbus portions of **Eye of Providence - プロビデンスの目** under the **GNU General Public License, version 3 only** (`GPL-3.0-only`). You may copy, modify and redistribute them under the terms in [LICENSE](LICENSE). This software comes without warranty, including any implied warranty of merchantability or fitness for a particular purpose.

This grant applies to the Nimbus contributions in this source distribution, including the renderer, interfaces, build scripts, tests, documentation, Nimbus-authored data and changes to upstream components. Nimbus-authored files carry `SPDX-License-Identifier: GPL-3.0-only` (any unmodified fingerprint-locked headers are covered identically by this grant). The copyright holders retain the rights they have not licensed. Separate Nimbus applications, game ports and services are outside this distribution.

## Where other terms apply

Third-party authors retain their copyrights and licenses. The [notices](THIRD_PARTY_NOTICES.txt) include license texts, credits and references. Preserve each applicable notice with the corresponding work.

| Material | Terms and origin |
|---|---|
| [Aurora integration](renderer/base/graphics/aurora) | Upstream portions are under [Aurora’s MIT license](renderer/base/graphics/aurora/LICENSE). Nimbus changes include renderer integration, platform support and compatibility header organization. |
| [magic_enum.hpp](renderer/base/graphics/aurora/include/magic_enum.hpp) | MIT, with its notice in the header. |
| [Graphics memory layout](renderer/base/graphics/gscore/include/gscore/gs_layout.h) | The marked Play! tables retain their BSD-2-Clause notice. |
| [Dawn patches](patches/dawn) | The original lines remain under the [Dawn and Tint terms](patches/dawn/LICENSE). The patch series adds EGL presentation and dynamic render state changes. |
| [SDL patch](patches/SDL3-3.4.10.android-surface-lock.patch) | The original SDL material retains the [zlib license](patches/SDL-LICENSE.txt). The patch marks the changes for surface synchronization on Android. |
| `hud_font.inc` | Roboto Medium, Apache-2.0. |
| `nimbus_ui_font.inc` | Lato subsets renamed Nimbus UI Sans, SIL Open Font License 1.1. |
| `retro_font.inc` | DejaVu Sans Mono Bold glyphs, covered by the DejaVu and Bitstream Vera notices. |
| Downloaded dependencies | The [dependency guide](DEPENDENCIES.md) and the license files in each upstream source tree identify the applicable terms. |

The font and artwork includes are under [native/sagas](renderer/base/native/sagas). The [Eye of Providence startup scene](renderer/base/native/sagas/providence_loading.hpp) is drawn procedurally. Nimbus artwork includes the menu icon and UI palette. The copyright license conveys no separate right to use a trademark to imply endorsement. Product names identify supported interfaces and optional tuning profiles.

## Source history

The standalone version prepared on 15 December 2026 separates the renderer from its original host, makes Nimbus profile verification optional, and reorganizes the compatibility headers. The [source notes](PROVENANCE.md) identify the upstream reference and explain how to inspect the included tables. Console firmware, proprietary SDK packages and games are outside this distribution.

### Sidecar license files

Thirteen Nimbus shader, register and row-table source files whose exact bytes are hashed by source-fingerprint and selector-inventory checks carry adjacent REUSE-style `<file>.license` sidecar files declaring `Copyright (c) 2026 The Nimbus Project.` and `SPDX-License-Identifier: GPL-3.0-only` without altering the hashed source bytes.
