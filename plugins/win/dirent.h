// dirent.h for the Windows builds: opendir/readdir/closedir over FindFirstFile, names in UTF-8.
#ifndef WOWBG3_WIN_DIRENT_H
#define WOWBG3_WIN_DIRENT_H
#include "wowbg3_posix.h"
#include <stdio.h>
#include <stdlib.h>
struct dirent { char d_name[MAX_PATH * 3]; };
typedef struct DIR { HANDLE h; WIN32_FIND_DATAW data; int first; struct dirent entry; } DIR;
static inline DIR* opendir(const char* path) {
    char pattern[1024];
    wchar_t w[1024];
    snprintf(pattern, sizeof pattern, "%s\\*", path);
    if (!MultiByteToWideChar(CP_UTF8, 0, pattern, -1, w, 1024)) return NULL;
    DIR* d = (DIR*)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->h = FindFirstFileW(w, &d->data);
    if (d->h == INVALID_HANDLE_VALUE) { free(d); return NULL; }
    d->first = 1;
    return d;
}
static inline struct dirent* readdir(DIR* d) {
    if (!d->first && !FindNextFileW(d->h, &d->data)) return NULL;
    d->first = 0;
    WideCharToMultiByte(CP_UTF8, 0, d->data.cFileName, -1, d->entry.d_name, sizeof d->entry.d_name, NULL, NULL);
    return &d->entry;
}
static inline int closedir(DIR* d) { FindClose(d->h); free(d); return 0; }
#endif
