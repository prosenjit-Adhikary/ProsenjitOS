#ifndef PROSENJIT_USER_DESKTOP_PLAN_H
#define PROSENJIT_USER_DESKTOP_PLAN_H

#include "desktop_manager.h"

/*
 * Build a dependency-first installation/startup plan for one registered
 * desktop profile. This is a pure host-side planning API: it performs no
 * package I/O, trust decision, process launch, or lifecycle transition.
 *
 * On success, out_ids contains each dependency exactly once followed by
 * desktop_id. On failure, out_count is zero and out_ids is left untouched.
 */
int pros_dml_plan(const struct pros_dml_manager *manager,
                  const char *desktop_id,
                  char out_ids[][PROS_DML_ID_MAX],
                  uint32_t capacity,
                  uint32_t *out_count);

#endif
