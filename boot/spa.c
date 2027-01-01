/* Initialize only the imported-pool namespace from spa_init(). The rest
 * requires the DMU, ARC, vdev and taskq infrastructure. Include the gate
 * source to use the same private AVL tree as spa_next() and spa_lookup(). */
#include <spa_misc.c>
#include "zfs.h"

void
boot_spa_init(void)
{
	mutex_init(&spa_namespace_lock, NULL, MUTEX_DEFAULT, NULL);
	avl_create(&spa_namespace_avl, spa_name_compare, sizeof (spa_t),
	    offsetof(spa_t, spa_avl));
}
