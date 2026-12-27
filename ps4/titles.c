/* See titles.h. */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "after.h"
#include "pkg.h"
#include "titles.h"

#ifndef TITLE_DIRS
/* On the console's disk, and of games on an external one. */
#define TITLE_DIRS "/user/appmeta", "/user/appmeta/external", "/system_data/priv/appmeta", \
                   "/system_data/priv/appmeta/external"
#endif
#define MAX_TITLES 2000
#define MAX_PARAM  (1024 * 1024)

static int by_name(const void *a, const void *b)
{
    const title *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->id, y->id);
}

/* The name in dir/param.json (PS5) or dir/param.sfo (PS4). */
static void read_name(const char *dir, title *t)
{
    static const char *const files[] = { "param.json", "param.sfo" };
    size_t i;
    for (i = 0; i < 2 && !t->name[0]; i++) {
        char path[320];
        uint8_t *b;
        FILE *f;
        snprintf(path, sizeof(path), "%s/%s/%s", dir, t->id, files[i]);
        if (!(f = fopen(path, "rb")))
            continue;
        if ((b = malloc(MAX_PARAM + 1))) {
            size_t n = fread(b, 1, MAX_PARAM, f);
            b[n] = 0;
            pkg_param_name(b, (uint32_t)n, t->name, sizeof(t->name));
        }
        free(b);
        fclose(f);
    }
}

int titles_read(title **out, const char *own)
{
    static const char *const dirs[] = { TITLE_DIRS };
    title *all = NULL;
    int n = 0, opened = 0, i;
    size_t k;

    *out = NULL;
    for (k = 0; k < sizeof(dirs) / sizeof(dirs[0]); k++) {
        DIR *d = opendir(dirs[k]);
        struct dirent *e;
        if (!d)
            continue;
        opened = 1;
        while (n < MAX_TITLES && (e = readdir(d))) {
            title *more;
            /* NPXS: parts of the system. */
            if (!after_good_title(e->d_name) || strncmp(e->d_name, "NPXS", 4) == 0 ||
                (own && strcmp(e->d_name, own) == 0))
                continue;
            for (i = 0; i < n && strcmp(all[i].id, e->d_name) != 0; i++)
                ;
            if (i == n) {
                if (!(more = realloc(all, (size_t)(n + 1) * sizeof(*all))))
                    break;
                all = more;
                memset(&all[n], 0, sizeof(all[n]));
                snprintf(all[n].id, sizeof(all[n].id), "%.9s", e->d_name);
                n++;
            }
            read_name(dirs[k], &all[i]);
        }
        closedir(d);
    }
    for (i = 0; i < n; i++)
        if (!all[i].name[0])
            snprintf(all[i].name, sizeof(all[i].name), "%s", all[i].id);
    if (n)
        qsort(all, (size_t)n, sizeof(*all), by_name);
    *out = all;
    return opened ? n : -1;
}
