// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// The renderer's lock-free hand-offs (nimbus/lockfree.hpp) under the Sagas namespace.
#pragma once
#include <nimbus/lockfree.hpp>
namespace nimbus::sagas {
using lockfree::Event;
using lockfree::Latest;
using lockfree::MpmcRing;
using lockfree::SpscRing;
}  // namespace nimbus::sagas
