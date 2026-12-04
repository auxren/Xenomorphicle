// Per-output scale of the autotune table. 0 = none, 1 = 1 V/oct, 2 = 1.2 V/oct.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "OC_config.h"

namespace OC {
extern uint8_t autotune_scale[DAC_CHANNEL_COUNT];
}
