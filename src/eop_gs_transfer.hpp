// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <providence/eop.h>
#include <cstdint>
#include <memory>
#include <vector>

namespace eop {
// The renderer owns the link. A producer can safely detect a closed context.
struct GsConnection {
  EopContext* context;
};
std::weak_ptr<GsConnection> gs_connection(EopContext* context);
void gs_download(const GsConnection& connection, const std::vector<uint8_t>& hidden,
                 uint64_t frame, uint64_t key, std::vector<uint8_t>& pixels);
}  // namespace eop
