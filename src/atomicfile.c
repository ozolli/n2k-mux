/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Olivier Zolli */

/* atomicfile.c — cf. atomicfile.h. */

#include "atomicfile.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

int file_replace(const char *path, const void *buf, size_t len)
{
    char tmp[576];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
        return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    /* Répertoire parent absent : créé (un niveau) puis nouvel essai. Seulement
     * dans ce cas : un mkdir systématique échouait à chaque écriture. */
    char *slash = strrchr(tmp, '/');          /* ".tmp" n'a pas de '/' */
    if (fd < 0 && errno == ENOENT && slash && slash != tmp) {
        *slash = '\0';
        mkdir(tmp, 0755);
        *slash = '/';
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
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
