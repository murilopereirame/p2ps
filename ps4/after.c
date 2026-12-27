/* See after.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "after.h"

void after_label(const after_choice *c, const char *app, char *out, size_t n)
{
    switch (c->action) {
    case AFTER_EXIT:    snprintf(out, n, "Exit %s", app); break;
    case AFTER_REST:    snprintf(out, n, "Enter rest mode"); break;
    case AFTER_OFF:     snprintf(out, n, "Turn off"); break;
    case AFTER_RESTART: snprintf(out, n, "Restart"); break;
    case AFTER_APP:
    case AFTER_ITEM:    snprintf(out, n, "Launch %s", c->name); break;
    default:            snprintf(out, n, "Do nothing"); break;
    }
}

void after_sentence(const after_choice *c, const char *app, const char *console,
                    char *out, size_t n)
{
    switch (c->action) {
    case AFTER_EXIT:    snprintf(out, n, "%s closes", app); break;
    case AFTER_REST:    snprintf(out, n, "The %s enters rest mode", console); break;
    case AFTER_OFF:     snprintf(out, n, "The %s turns off", console); break;
    case AFTER_RESTART: snprintf(out, n, "The %s restarts", console); break;
    case AFTER_APP:
    case AFTER_ITEM:    snprintf(out, n, "%s starts", c->name); break;
    default:            snprintf(out, n, "Nothing happens"); break;
    }
}

int after_good_title(const char *id)
{
    int i;
    for (i = 0; i < 9; i++)
        if (i < 4 ? id[i] < 'A' || id[i] > 'Z' : id[i] < '0' || id[i] > '9')
            return 0;
    return id[9] == '\0';
}

void after_set_name(after_choice *c, const char *name)
{
    char *p;
    snprintf(c->name, sizeof(c->name), "%s", name);
    for (p = c->name; *p; p++)
        if ((unsigned char)*p < 32)
            *p = ' ';
}

/* One line: action, title id, name, path, with tabs between them. */
void after_save(const char *path, const after_choice *c)
{
    char tmp[512];
    FILE *f;
    int ok;
    if (c->action == AFTER_NOTHING) {
        unlink(path);
        return;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!(f = fopen(tmp, "w")))
        return;
    ok = fprintf(f, "%d\t%s\t%s\t%s\n", c->action, c->title_id, c->name, c->remote) > 0;
    if (fclose(f) == 0 && ok)
        rename(tmp, path);
}

void after_load(const char *path, after_choice *c)
{
    char line[1300], *part[4] = { line, "", "", "" };
    FILE *f = fopen(path, "r");
    int i;

    memset(c, 0, sizeof(*c));
    if (!f)
        return;
    if (!fgets(line, sizeof(line), f))
        line[0] = '\0';
    fclose(f);
    line[strcspn(line, "\r\n")] = '\0';
    for (i = 1; i < 4; i++) {
        char *tab = strchr(part[i - 1], '\t');
        if (!tab)
            return;
        *tab = '\0';
        part[i] = tab + 1;
    }
    i = atoi(line);
    if (i <= AFTER_NOTHING || i >= AFTER_COUNT ||
        (part[1][0] && !after_good_title(part[1])) || (i == AFTER_APP && !part[1][0]))
        return;
    c->action = i;
    snprintf(c->title_id, sizeof(c->title_id), "%s", part[1]);
    after_set_name(c, part[2]);
    snprintf(c->remote, sizeof(c->remote), "%s", part[3]);
}
