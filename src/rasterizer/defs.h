#pragma once

#include "Framebuffer/Framebuffer.hpp"

#define WIDTH 1000
#define HEIGHT 500

using FB = dwrast::Framebuffer<WIDTH, HEIGHT>;

// template<uint64_t width, uint64_t height>
// using FB2 = dwrast::Framebuffer<width, height>;