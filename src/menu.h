#ifndef XREAL_MENU_H
#define XREAL_MENU_H

#define MENU_MAX_APPS 64

struct app_entry {
    char id[48];
    char name[80];
    char exec[256];
    char args[128];
    char env[192];
    char kind[24];
    char dir[160];
    char ext[80];
};

/* Reads the tab-separated list written by /usrdata/opt/lib/scan_apps.sh.
 * Returns the number of apps, or -1 if the file cannot be read. */
int menu_load(const char *path, struct app_entry *apps, int max_apps);

#endif
