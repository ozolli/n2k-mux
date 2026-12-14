/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/* atomicfile.c — cf. atomicfile.h. */

#include "atomicfile.h"
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

int file_replace(const char *path, const void *buf, size_t len)
{
    char tmp[576];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
        return -1;
    char *slash = strrchr(tmp, '/');          /* ".tmp" n'a pas de '/' */
    if (slash && slash != tmp) {
        *slash = '\0';
        mkdir(tmp, 0755);                     /* best-effort : existe déjà, droits */
        *slash = '/';
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    const char *p = buf;
    size_t n = 0;
    while (n < len) {
        ssize_t w = write(fd, p + n, len - n);
        if (w <= 0)
            break;
        n += (size_t)w;
    }
    if (close(fd) != 0 || n < len || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}
