#pragma once
#include <stdbool.h>

/* Only values below QUAL_COMPAT can be read from or saved to settings. */
typedef enum {
    QUAL_160P, QUAL_360P, QUAL_360P_ADFREE, QUAL_COMPAT, QUAL_COUNT
} VideoQuality;

static inline bool quality_360(int quality) {
    return quality == QUAL_360P || quality == QUAL_360P_ADFREE;
}
