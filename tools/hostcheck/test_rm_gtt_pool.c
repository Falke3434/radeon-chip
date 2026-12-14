#include "rchip/rm_gtt_pool.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    assert(!rm_gtt_pool_eligible(0));
    assert(!rm_gtt_pool_eligible(4095));
    assert(rm_gtt_pool_eligible(4096));
    assert(rm_gtt_pool_eligible(RM_GTT_POOL_MAX_BYTES));
    assert(!rm_gtt_pool_eligible(RM_GTT_POOL_MAX_BYTES + 4096));
    assert(!rm_gtt_pool_eligible(256u << 20));          /* mesa.library start probe size */
    assert(!rm_gtt_pool_must_evict(1u << 20, 0, 0));
    assert(!rm_gtt_pool_must_evict(1u << 20, RM_GTT_POOL_MAX_BYTES - (1u << 20), 3));
    assert(rm_gtt_pool_must_evict(1u << 20, RM_GTT_POOL_MAX_BYTES - (1u << 20) + 4096, 3));
    assert(rm_gtt_pool_must_evict(4096, 4096, RM_GTT_POOL_MAX_BLOCKS));
    assert(!rm_gtt_pool_must_evict(4096, 4096, RM_GTT_POOL_MAX_BLOCKS - 1));
    assert(rm_gtt_pool_must_evict(RM_GTT_POOL_MAX_BYTES, 4096, 1));
    assert(rm_gtt_pool_fits(65536, 65536));
    assert(!rm_gtt_pool_fits(65536 + 4096, 65536));
    assert(!rm_gtt_pool_fits(65536, 65536 + 4096));
    printf("test_rm_gtt_pool: PASS\n");
    return 0;
}
