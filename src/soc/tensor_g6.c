#include "soc/tensor_g6.h"

/* From press coverage and leaks; Google publishes no official table. */
const struct core_desc g6_cores[G6_NCORES] = {
    { CORE_C1_ULTRA, 4110 },
    { CORE_C1_PRO, 3380 }, { CORE_C1_PRO, 3380 },
    { CORE_C1_PRO, 3380 }, { CORE_C1_PRO, 3380 },
    { CORE_C1_PRO, 2650 }, { CORE_C1_PRO, 2650 },
};
