/* Host test: pure servo-rail recovery predicates (head enabled branch).
 * Compiled without ESP-IDF: only <stdbool.h>. */
#include "head_rail.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    /* Enabled + all live: no recovery, the rail/init/torque block is
     * skipped so the task does not re-run it every tick. */
    assert(!head_enabled_needs_recovery(false, true, false));
    /* Disabled torque dropped at runtime off->on: recover. */
    assert(head_enabled_needs_recovery(true, true, false));
    /* Bus not initialised (switch off at boot): recover + lazy init. */
    assert(head_enabled_needs_recovery(false, false, true));
    /* Rail physically off (power raise failed / off at boot): recover. */
    assert(head_enabled_needs_recovery(false, true, true));
    /* All false (bus not up, rail flagged on): still recover — lazy init is
     * required before any torque/pose frame. */
    assert(head_enabled_needs_recovery(false, false, false));
    assert(head_enabled_needs_recovery(true, false, false));
    assert(head_enabled_needs_recovery(true, false, true));
    assert(head_enabled_needs_recovery(false, false, true));
    printf("head_rail: all assertions passed\n");
    return 0;
}
