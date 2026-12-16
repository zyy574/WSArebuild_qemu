/* T1 local probe shim: dirent.h for MSVC (compact, FindFirstFile based). */
#pragma once
#include <windows.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

struct dirent {
    long d_ino;
    unsigned short d_reclen;
    unsigned short d_namlen;
    char d_name[260];
};

typedef struct DIR {
    HANDLE h;
    WIN32_FIND_DATAA f;
    struct dirent e;
    int first;
    char *name;
} DIR;

static inline DIR *opendir(const char *name) {
    DIR *dir = (DIR *)malloc(sizeof(DIR));
    char *pat;
    if (!dir) { errno = ENOMEM; return 0; }
    memset(dir, 0, sizeof(DIR));
    dir->h = INVALID_HANDLE_VALUE;
    dir->first = 1;
    dir->name = _strdup(name);
    pat = (char *)malloc(strlen(name) + 4);
    if (!pat) { free(dir); errno = ENOMEM; return 0; }
    strcpy(pat, name);
    strcat(pat, "\\*");
    dir->h = FindFirstFileA(pat, &dir->f);
    free(pat);
    if (dir->h == INVALID_HANDLE_VALUE) {
        int e = GetLastError();
        free(dir->name); free(dir);
        errno = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? ENOENT : EIO;
        return 0;
    }
    return dir;
}

static inline struct dirent *readdir(DIR *dir) {
    if (!dir) { errno = EBADF; return 0; }
    if (!dir->first) {
        if (!FindNextFileA(dir->h, &dir->f)) {
            int e = GetLastError();
            if (e == ERROR_NO_MORE_FILES) { errno = 0; return 0; }
            errno = EIO; return 0;
        }
    }
    dir->first = 0;
    memset(&dir->e, 0, sizeof(dir->e));
    dir->e.d_ino = 0;
    dir->e.d_reclen = sizeof(struct dirent);
    dir->e.d_namlen = (unsigned short)strlen(dir->f.cFileName);
    strncpy(dir->e.d_name, dir->f.cFileName, sizeof(dir->e.d_name) - 1);
    return &dir->e;
}

static inline int closedir(DIR *dir) {
    if (!dir) { errno = EBADF; return -1; }
    if (dir->h != INVALID_HANDLE_VALUE) FindClose(dir->h);
    free(dir->name); free(dir);
    return 0;
}