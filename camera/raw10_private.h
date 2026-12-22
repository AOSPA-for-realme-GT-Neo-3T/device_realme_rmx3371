// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "raw10.h"

static bool fits(size_t size, size_t stride, size_t used, size_t rows)
{
    return used && stride >= used && size >= used &&
           rows && rows - 1 <= (size - used) / stride;
}

static unsigned sample(const uint8_t *group, unsigned i)
{
    return (group[i] << 2) | ((group[4] >> (2 * i)) & 3);
}
