#pragma once

#include <vise/offline_core.hpp>

#include <cstdint>

namespace vise::core {
void apply_sony_pause_input(offline::Core::PauseInput& input) noexcept;

offline::Core::PauseInput sample_pause_input(const vise_draw_api_v1& draw,
                                             uint64_t image_base = 0u) noexcept;
}
