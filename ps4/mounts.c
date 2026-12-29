/* See mounts.h. */
#include <stdio.h>
#include <string.h>

#include "mounts.h"

static p2f_mount *list;
static size_t count;

int mounts_read(p2f_client *c)
{
    p2f_mount *m;
    size_t n;
    int rc = p2f_mounts(c, &m, &n);
    if (rc == P2F_OK) {
        p2f_mounts_free(list, count);
        list = m;
        count = n;
    }
    return rc;
}

int mounts_count(void)
{
    return (int)count;
}

const p2f_mount *mounts_get(int i)
{
    return &list[i];
}

int mounts_find(const char *path)
{
    size_t i, len = p2f_mount_len(path);
    for (i = 0; i < count; i++)
        if (strlen(list[i].path) == len && strncmp(list[i].path, path, len) == 0)
            return (int)i;
    return -1;
}

void mounts_save(const char *file, int i)
{
    FILE *f = fopen(file, "w");
    if (!f)
        return;
    fprintf(f, "%s\n", list[i].name);
    fclose(f);
}

int mounts_first(const char *file)
{
    char name[256] = "";
    FILE *f = fopen(file, "r");
    int i, start = -1;
    if (f) {
        if (!fgets(name, sizeof(name), f))
            name[0] = '\0';
        name[strcspn(name, "\n")] = '\0';
        fclose(f);
    }
    for (i = 0; i < (int)count; i++) {
        if (strcmp(list[i].name, name) == 0)
            return i;
        if (list[i].is_start)
            start = i;
    }
    return start;
}

const char *path_text(const char *path)
{
    return p2f_mount_len(path) ? path + sizeof(P2F_MOUNT_PREFIX) - 1 : path;
}
