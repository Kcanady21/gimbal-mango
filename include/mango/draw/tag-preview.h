#ifndef MANGO_DRAW_TAG_PREVIEW_H
#define MANGO_DRAW_TAG_PREVIEW_H

/* Gimbal (O4a): small pictures of each tag, shown by a bar on hover
 * (`mmsg dispatch tagpreview,<tag>`). Local patch, branch
 * local/bar-workspaces. */

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>

/* Take a snapshot of the tag m shows now (call before it switches away). */
void tag_preview_snapshot_current(Monitor *m);
/* Hide the preview card if one is showing. */
void tag_preview_hide(void);
/* The pointer moved: hide the card once it leaves the bar it was asked from. */
void tag_preview_pointer_motion(void);
/* m is going away: drop its snapshots and its card. */
void tag_preview_monitor_destroy(Monitor *m);

#endif
