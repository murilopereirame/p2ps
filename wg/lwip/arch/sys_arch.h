/* lwIP OS layer on POSIX threads (sys_arch.c). */
#ifndef LWIP_ARCH_SYS_ARCH_H
#define LWIP_ARCH_SYS_ARCH_H

#include <stddef.h>

typedef struct sys_sem_impl *sys_sem_t;
typedef struct sys_mutex_impl *sys_mutex_t;
typedef struct sys_mbox_impl *sys_mbox_t;
typedef struct sys_thread_impl *sys_thread_t;
typedef int sys_prot_t;

#define SYS_SEM_NULL   NULL
#define SYS_MBOX_NULL  NULL

#define sys_sem_valid(s)            ((s) != NULL && *(s) != NULL)
#define sys_sem_set_invalid(s)      do { if (s) *(s) = NULL; } while (0)
#define sys_mutex_valid(m)          ((m) != NULL && *(m) != NULL)
#define sys_mutex_set_invalid(m)    do { if (m) *(m) = NULL; } while (0)
#define sys_mbox_valid(b)           ((b) != NULL && *(b) != NULL)
#define sys_mbox_set_invalid(b)     do { if (b) *(b) = NULL; } while (0)

#endif
