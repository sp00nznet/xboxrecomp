/* The fixture package gone (tests/mods_cmake): not built for this release,
 * so its accessor gives NULL and the generated table skips it. It sits
 * before third-party entries, so a table that compacted the mods but not
 * their origins would mark the wrong ones. */
#include <stddef.h>

const void *gone_mod(void);
const void *gone_mod(void)
{
    return NULL;
}
