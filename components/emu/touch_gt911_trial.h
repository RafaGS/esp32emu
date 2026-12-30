#pragma once
#include "touch_gt911_strict.h"
/* Preliminary completion-time budget; does NOT bound a blocked bus call. */
#define TOUCH_GT911_TRIAL_READ_BUDGET_US UINT64_C(100000)
#define TOUCH_GT911_TRIAL_TRANSACTION_MS 20
/* Main calls prepare once after BSP touch_init(), before supervisor starts.
 * Supervisor is sole consumer of raw GT911 reports. DOWN coordinates are
 * rotated into picture space; other kinds have zero coordinates. */
bool touch_gt911_trial_prepare(void);
touch_sample_t touch_gt911_trial_poll(void);
