/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/* test/pin_digest <file>: `<scheme> <digest>`, plugin-db's pin.h digest of the file (elf-load/1 of an ELF file, file/1 of
 * every other), for test/test_rehash.sh */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include <plugin-db/pin.h>

int main(int argc, char **argv)
{
    char hex[PHD_SHA256_HEX_LEN + 1];
    int fd = argc == 2 ? open(argv[1], O_RDONLY | O_CLOEXEC) : -1;
    const char *scheme = fd < 0 ? NULL : phd_pin_fd_scheme(fd);

    if (!scheme || phd_pin_fd_digest(fd, hex) != 0)
        return 1;
    printf("%s %s\n", scheme, hex);
    return 0;
}
