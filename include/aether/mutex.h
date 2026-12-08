#ifndef KERNEL_SYNC_MUTEX_H
#define KERNEL_SYNC_MUTEX_H

#include <stdbool.h>

#include <aether/spinlock.h>

struct task_struct;

typedef struct {
	spinlock_t     lock;
	bool           locked;
	struct task_struct *owner;
	struct task_struct *waiters;  ///< \brief linked via task->mutex_next
} mutex_t;

#define MUTEX_INIT { .lock = SPINLOCK_INIT, .locked = false, \
                     .owner = NULL, .waiters = NULL }

void mutex_lock(mutex_t *m);
void mutex_unlock(mutex_t *m);
bool mutex_try_lock(mutex_t *m);

#endif
