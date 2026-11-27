#include "menu.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void copy_field(char *dst, size_t size, const char *src, size_t len) {
    if (size == 0) return;
    if (len >= size) len = size - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int split_tabs(char *line, char **fields, int max_fields) {
    int n = 0;
    fields[n++] = line;
    for (char *p = line; *p; p++) {
        if (*p == '\t') {
            *p = '\0';
            if (n < max_fields) fields[n++] = p + 1;
        }
    }
    return n;
}

int menu_load(const char *path, struct app_entry *apps, int max_apps) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    char line[640];
    int count = 0;
    while (count < max_apps && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0 || line[0] == '#') continue;

        char *field[8] = {0};
        int n = split_tabs(line, field, 8);
        if (n < 3) continue;
        if (field[2][0] == '\0') continue;

        struct app_entry *a = &apps[count];
        memset(a, 0, sizeof(*a));
        copy_field(a->id, sizeof(a->id), field[0], strlen(field[0]));
        copy_field(a->name, sizeof(a->name), field[1], strlen(field[1]));
        copy_field(a->exec, sizeof(a->exec), field[2], strlen(field[2]));
        if (n > 3) copy_field(a->args, sizeof(a->args), field[3], strlen(field[3]));
        if (n > 4) copy_field(a->env, sizeof(a->env), field[4], strlen(field[4]));
        if (n > 5) copy_field(a->kind, sizeof(a->kind), field[5], strlen(field[5]));
        if (n > 6) copy_field(a->dir, sizeof(a->dir), field[6], strlen(field[6]));
        if (n > 7) copy_field(a->ext, sizeof(a->ext), field[7], strlen(field[7]));
        if (a->name[0] == '\0') copy_field(a->name, sizeof(a->name), a->id, strlen(a->id));
        count++;
    }
    fclose(f);
    return count;
}
