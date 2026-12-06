/*
 * lwIP OS layer on POSIX threads: semaphores, mutexes, mailboxes, threads
 * and the clock. Works on the PS4 (OpenOrbis libc) and on desktop systems,
 * where the tests run it.
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "lwip/opt.h"
#include "lwip/sys.h"
#include "p2f_platform.h"

struct sys_sem_impl {
    pthread_mutex_t m;
    pthread_cond_t c;
    unsigned count;
};

struct sys_mutex_impl {
    pthread_mutex_t m;
};

struct sys_mbox_impl {
    pthread_mutex_t m;
    pthread_cond_t not_empty, not_full;
    void **q;
    int size, head, count;
};

struct sys_thread_impl {
    pthread_t t;
};

u32_t sys_now(void)
{
    return (u32_t)p2f_platform_now_ms();
}

void sys_init(void)
{
}

/* Wait on c for at most ms (0 = forever). Return 0, or ETIMEDOUT. */
static int cond_wait_ms(pthread_cond_t *c, pthread_mutex_t *m, u32_t ms)
{
    struct timeval now;
    struct timespec abs;
    if (ms == 0)
        return pthread_cond_wait(c, m);
    gettimeofday(&now, NULL);
    abs.tv_sec = now.tv_sec + (time_t)(ms / 1000);
    abs.tv_nsec = (long)now.tv_usec * 1000L + (long)(ms % 1000) * 1000000L;
    if (abs.tv_nsec >= 1000000000L) {
        abs.tv_sec++;
        abs.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(c, m, &abs);
}

/* ---- Semaphores --------------------------------------------------------- */

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
    struct sys_sem_impl *s = calloc(1, sizeof(*s));
    if (!s)
        return ERR_MEM;
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, NULL);
    s->count = count;
    *sem = s;
    return ERR_OK;
}

void sys_sem_signal(sys_sem_t *sem)
{
    struct sys_sem_impl *s = *sem;
    pthread_mutex_lock(&s->m);
    s->count++;
    pthread_cond_signal(&s->c);
    pthread_mutex_unlock(&s->m);
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
    struct sys_sem_impl *s = *sem;
    u32_t start = sys_now(), waited;
    pthread_mutex_lock(&s->m);
    while (s->count == 0) {
        u32_t left = 0;
        if (timeout) {
            waited = sys_now() - start;
            if (waited >= timeout) {
                pthread_mutex_unlock(&s->m);
                return SYS_ARCH_TIMEOUT;
            }
            left = timeout - waited;
        }
        cond_wait_ms(&s->c, &s->m, left);
    }
    s->count--;
    pthread_mutex_unlock(&s->m);
    waited = sys_now() - start;
    return waited == SYS_ARCH_TIMEOUT ? waited - 1 : waited;
}

void sys_sem_free(sys_sem_t *sem)
{
    struct sys_sem_impl *s = *sem;
    if (!s)
        return;
    pthread_cond_destroy(&s->c);
    pthread_mutex_destroy(&s->m);
    free(s);
    *sem = NULL;
}

/* ---- Mutexes ------------------------------------------------------------ */

err_t sys_mutex_new(sys_mutex_t *mutex)
{
    struct sys_mutex_impl *m = calloc(1, sizeof(*m));
    if (!m)
        return ERR_MEM;
    pthread_mutex_init(&m->m, NULL);
    *mutex = m;
    return ERR_OK;
}

void sys_mutex_lock(sys_mutex_t *mutex)
{
    pthread_mutex_lock(&(*mutex)->m);
}

void sys_mutex_unlock(sys_mutex_t *mutex)
{
    pthread_mutex_unlock(&(*mutex)->m);
}

void sys_mutex_free(sys_mutex_t *mutex)
{
    if (!*mutex)
        return;
    pthread_mutex_destroy(&(*mutex)->m);
    free(*mutex);
    *mutex = NULL;
}

/* ---- Mailboxes (bounded queues of pointers) ----------------------------- */

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
    struct sys_mbox_impl *b = calloc(1, sizeof(*b));
    if (!b)
        return ERR_MEM;
    if (size <= 0)
        size = 64;
    b->q = calloc((size_t)size, sizeof(void *));
    if (!b->q) {
        free(b);
        return ERR_MEM;
    }
    b->size = size;
    pthread_mutex_init(&b->m, NULL);
    pthread_cond_init(&b->not_empty, NULL);
    pthread_cond_init(&b->not_full, NULL);
    *mbox = b;
    return ERR_OK;
}

static void mbox_put(struct sys_mbox_impl *b, void *msg)
{
    b->q[(b->head + b->count) % b->size] = msg;
    b->count++;
    pthread_cond_signal(&b->not_empty);
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    struct sys_mbox_impl *b = *mbox;
    pthread_mutex_lock(&b->m);
    while (b->count == b->size)
        pthread_cond_wait(&b->not_full, &b->m);
    mbox_put(b, msg);
    pthread_mutex_unlock(&b->m);
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
    struct sys_mbox_impl *b = *mbox;
    err_t rc = ERR_OK;
    pthread_mutex_lock(&b->m);
    if (b->count == b->size)
        rc = ERR_MEM;
    else
        mbox_put(b, msg);
    pthread_mutex_unlock(&b->m);
    return rc;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
    return sys_mbox_trypost(mbox, msg);
}

static void *mbox_take(struct sys_mbox_impl *b)
{
    void *msg = b->q[b->head];
    b->head = (b->head + 1) % b->size;
    b->count--;
    pthread_cond_signal(&b->not_full);
    return msg;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
    struct sys_mbox_impl *b = *mbox;
    u32_t start = sys_now(), waited;
    void *m;
    pthread_mutex_lock(&b->m);
    while (b->count == 0) {
        u32_t left = 0;
        if (timeout) {
            waited = sys_now() - start;
            if (waited >= timeout) {
                pthread_mutex_unlock(&b->m);
                if (msg)
                    *msg = NULL;
                return SYS_ARCH_TIMEOUT;
            }
            left = timeout - waited;
        }
        cond_wait_ms(&b->not_empty, &b->m, left);
    }
    m = mbox_take(b);
    pthread_mutex_unlock(&b->m);
    if (msg)
        *msg = m;
    waited = sys_now() - start;
    return waited == SYS_ARCH_TIMEOUT ? waited - 1 : waited;
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg)
{
    struct sys_mbox_impl *b = *mbox;
    void *m;
    pthread_mutex_lock(&b->m);
    if (b->count == 0) {
        pthread_mutex_unlock(&b->m);
        return SYS_MBOX_EMPTY;
    }
    m = mbox_take(b);
    pthread_mutex_unlock(&b->m);
    if (msg)
        *msg = m;
    return 0;
}

void sys_mbox_free(sys_mbox_t *mbox)
{
    struct sys_mbox_impl *b = *mbox;
    if (!b)
        return;
    pthread_cond_destroy(&b->not_empty);
    pthread_cond_destroy(&b->not_full);
    pthread_mutex_destroy(&b->m);
    free(b->q);
    free(b);
    *mbox = NULL;
}

/* ---- Threads ------------------------------------------------------------ */

struct thread_start {
    lwip_thread_fn fn;
    void *arg;
};

static void *thread_main(void *p)
{
    struct thread_start s = *(struct thread_start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg,
                            int stacksize, int prio)
{
    struct sys_thread_impl *t = calloc(1, sizeof(*t));
    struct thread_start *s = malloc(sizeof(*s));
    pthread_attr_t attr;
    (void)name;
    (void)prio;
    if (!t || !s) {
        free(t);
        free(s);
        return NULL;
    }
    s->fn = thread;
    s->arg = arg;
    pthread_attr_init(&attr);
    if (stacksize > 0)
        pthread_attr_setstacksize(&attr, (size_t)stacksize);
    if (pthread_create(&t->t, &attr, thread_main, s) != 0) {
        pthread_attr_destroy(&attr);
        free(t);
        free(s);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    pthread_detach(t->t);
    return t;
}

/* ---- SYS_ARCH_PROTECT: one recursive lock ------------------------------- */

static pthread_mutex_t prot_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t prot_owner;
static int prot_depth;

sys_prot_t sys_arch_protect(void)
{
    pthread_t self = pthread_self();
    if (prot_depth > 0 && pthread_equal(prot_owner, self)) {
        prot_depth++;
        return 0;
    }
    pthread_mutex_lock(&prot_lock);
    prot_owner = self;
    prot_depth = 1;
    return 0;
}

void sys_arch_unprotect(sys_prot_t pval)
{
    (void)pval;
    if (--prot_depth == 0)
        pthread_mutex_unlock(&prot_lock);
}
