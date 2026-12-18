// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "hw/pvr/ta_ctx.h"

namespace gles {
// Requires per-strip sorting and fixed-index primitive restart.
void groupCourtDraws(rend_context& ctx, const glm::mat4& m);
}
