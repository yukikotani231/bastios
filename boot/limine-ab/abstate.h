#ifndef LIB__ABSTATE_H__
#define LIB__ABSTATE_H__

#include <stddef.h>

// The menu entry the disk's boot state asks for; `entry` without one.
size_t abstate_select(size_t entry);

// Called by panic(): if this start was to try a new system, restarts the
// machine instead of waiting for a key that nobody may be there to press.
// The boot state then falls back to the system known to work.
void abstate_panic(void);

#endif
