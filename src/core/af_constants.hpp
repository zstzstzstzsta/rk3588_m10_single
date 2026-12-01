#pragma once

/**
 * =============================================================================
 * M10 Autofocus Centralized System Constants Umbrella Header
 * =============================================================================
 * Unifies all timing, algorithm, continuous autofocus (CAF), dual-camera,
 * and media pipeline constants for M10.
 * The legacy M14 MCU serial protocol header was physically removed (ALG-01):
 * M10 drives the E5739A lens directly via MS41908 SPI, so no UART frame
 * constants are part of this build.
 */
#include "af_timing_constants.hpp"
#include "af_algorithm_constants.hpp"
#include "af_pipeline_constants.hpp"
#include "af_caf_constants.hpp"
