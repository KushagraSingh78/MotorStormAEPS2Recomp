#pragma once

#include "ps2_runtime.h"

namespace msae::decomp
{
    // Install all enabled strict 1:1 decompiled Graphics & Audio EE pipeline hooks.
    // All modules default to OFF unless MSAE_DECOMP_ALL=1 or the individual
    // MSAE_DECOMP_<MODULE>=1 env var is set.
    void installAllHooks(PS2Runtime &runtime);
} // namespace msae::decomp
