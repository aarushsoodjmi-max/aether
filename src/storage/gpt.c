/* gpt.c - read and VERIFY a GPT (header + entry-array CRC32). Used to detect an existing partition table before it is
 * destroyed, and to verify, with code independent of sfdisk, the table that sfdisk just wrote. Read-only; 512-byte sectors.
 * CRC32 here is the plain IEEE checksum the GPT format specifies - an integrity check, not cryptography. */
#define _GNU_SOURCE
#include "storage_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

unsigned long storage_crc32(const void *data, size_t len)
{
    static uint32_t tab[256];
    static int init;
    const unsigned char *p = data;
    uint32_t c = 0xFFFFFFFFu;

    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;

            for (int k = 0; k < 8; k++)
                v = (v & 1u) ? (v >> 1) ^ 0xEDB88320u : v >> 1;
            tab[i] = v;
        }
        init = 1;
    }
    for (size_t i = 0; i < len; i++)
        c = tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return (unsigned long)(c ^ 0xFFFFFFFFu);
}

static uint32_t le32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const unsigned char *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }

static void guid_text(const unsigned char *g, char *out, size_t sz)
{
    snprintf(out, sz, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", le32(g), (unsigned)(g[4] | g[5] << 8),
             (unsigned)(g[6] | g[7] << 8), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

static int pread_full(int fd, void *buf, size_t n, off_t off)
{
    size_t got = 0;

    while (got < n) {
        ssize_t r = pread(fd, (char *)buf + got, n - got, off + (off_t)got);

        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

int storage_gpt_read(const char *path, StorageGpt *g, char *err, size_t errsz)
{
    unsigned char hdr[512], *ents = NULL;
    uint32_t hsize, crc, nents, esize, ecrc;
    uint64_t elba;
    int fd, rc = -1;

    memset(g, 0, sizeof(*g));
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) { stp_errf(err, errsz, "cannot open %s: %s", path, strerror(errno)); return -1; }
    if (pread_full(fd, hdr, sizeof(hdr), 512) < 0) {
        /* shorter than two sectors: certainly no GPT */
        close(fd);
        return 1;
    }
    if (memcmp(hdr, "EFI PART", 8) != 0) { close(fd); return 1; }
    g->signature = 1;
    hsize = le32(hdr + 12);
    if (hsize < 92 || hsize > 512) { stp_errf(err, errsz, "GPT header size %u is invalid", hsize); goto out; }
    crc = le32(hdr + 16);
    memset(hdr + 16, 0, 4);
    if (storage_crc32(hdr, hsize) != crc) { stp_errf(err, errsz, "GPT header CRC mismatch (table damaged)"); goto out; }
    elba = le64(hdr + 72); nents = le32(hdr + 80); esize = le32(hdr + 84); ecrc = le32(hdr + 88);
    if (esize != 128 || nents == 0 || nents > 128 || elba < 2 || elba > (1ULL << 40)) {
        stp_errf(err, errsz, "GPT entry array parameters are invalid"); goto out;
    }
    ents = malloc((size_t)nents * esize);
    if (!ents) { stp_errf(err, errsz, "out of memory"); goto out; }
    if (pread_full(fd, ents, (size_t)nents * esize, (off_t)(elba * 512)) < 0) {
        stp_errf(err, errsz, "cannot read the GPT entry array"); goto out;
    }
    if (storage_crc32(ents, (size_t)nents * esize) != ecrc) { stp_errf(err, errsz, "GPT entry array CRC mismatch (table damaged)"); goto out; }
    g->disk_lbas = le64(hdr + 32) + 1;
    guid_text(hdr + 56, g->disk_guid, sizeof(g->disk_guid));
    for (uint32_t i = 0; i < nents; i++) {
        const unsigned char *e = ents + (size_t)i * esize;
        int zero = 1;
        StorageGptPart *p;

        for (int k = 0; k < 16; k++) if (e[k]) zero = 0;
        if (zero) continue;
        p = &g->parts[g->nparts++];
        guid_text(e, p->type_guid, sizeof(p->type_guid));
        guid_text(e + 16, p->part_guid, sizeof(p->part_guid));
        p->first_lba = le64(e + 32);
        p->last_lba = le64(e + 40);
        for (int k = 0; k < 36; k++) {
            unsigned c = (unsigned)(e[56 + k * 2] | e[57 + k * 2] << 8);

            if (c == 0) { p->name[k] = '\0'; break; }
            p->name[k] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
            p->name[k + 1] = '\0';
        }
    }
    g->valid = 1;
    rc = 0;
out:
    free(ents);
    close(fd);
    return rc;
}
