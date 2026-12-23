#pragma once

#include <stdint.h>
#include <string.h>

namespace wire {

struct Ring {
    uint8_t *data = nullptr;
    uint32_t size = 0;

    void read(uint32_t from, uint8_t *out, uint32_t count) const {
        const uint32_t start = from & (size - 1);
        const uint32_t first = count < size - start ? count : size - start;
        memcpy(out, data + start, first);
        memcpy(out + first, data, count - first);
    }

    void write(uint32_t to, const uint8_t *in, uint32_t count) const {
        const uint32_t start = to & (size - 1);
        const uint32_t first = count < size - start ? count : size - start;
        memcpy(data + start, in, first);
        memcpy(data, in + first, count - first);
    }
};

}
