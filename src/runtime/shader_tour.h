// Shader tour: plays through the levels by itself so every pipeline gets recorded and precompiled.
#pragma once

#include <cstdint>

namespace shader_tour
{
// Each UGameEngine::Tick (Game Thread).
void Tick(uint32_t engine);
} // namespace shader_tour
