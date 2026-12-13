#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Only the decoder thread uses this session. Teardown follows its join. */
bool compat_open(void);
void compat_reset(void);
void compat_close(void);
typedef void (*CompatOutput)(unsigned width, unsigned height);
bool compat_decode(uint8_t *data, size_t size, uint16_t *rgb, unsigned pitch,
                   unsigned rows, CompatOutput output);
