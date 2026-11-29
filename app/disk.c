/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026 Charles Vestal */
/* The disk (disk.h): FAT12 read in place from the data flash, and beside it the built-in volume, the same format
 * read from the firmware's own image (read-only: the shipped droplets and currents). A path looks on the disk
 * first, then built in. The geometry comes from each boot sector, so a disk the computer formatted again still
 * reads. Long names (VFAT) are read; the disk is written by disk mode (msc.c), a droplet's data
 * (disk_write_file) and disk_format_default. Part of the unity build (app.c). */
#include "disk.h"
#include "disk_image.h"                     /* the empty disk (tools/mkdisk.py) */
#include "builtin_image.h"                  /* the built-in volume (tools/mkdisk.py --builtin) */

typedef struct {
    uint32_t fat_lba, root_lba, root_n, data_lba, nclusters, spc;   /* in sectors; spc: sectors a cluster */
    uint32_t nfat, spf;                     /* the FATs: how many, sectors each */
    uint32_t sectors;                       /* the volume's size */
    uint8_t ok, id;                         /* id: DISK_VOL or BUILTIN_VOL */
} vol_t;
static vol_t vols[2] = {{0, 0, 0, 0, 0, 0, 0, 0, DISK_SECTORS, 0, DISK_VOL},
                        {0, 0, 0, 0, 0, 0, 0, 0, BUILTIN_SECTORS, 0, BUILTIN_VOL}};
static vol_t *dv = &vols[DISK_VOL];         /* the volume being read */
#define dk (*dv)

/* writes (disk mode's, a droplet's file) go through one 4 KB flash sector held in RAM: what reads it sees it */
static uint8_t blk[4096] PLAT_POOL;
static int32_t wc_off = -1;                 /* the sector held (offset from DISK_LO), -1 none */
static uint8_t wc_dirty;

const uint8_t *disk_sector(uint32_t lba)
{
    uint32_t off = lba * 512u;
    if (lba >= DISK_SECTORS)
        return 0;
    if ((int32_t)(off & ~4095u) == wc_off)
        return blk + (off & 4095u);
    return plat_data(DISK_LO + off);
}

/* sector lba of the volume being read */
static const uint8_t *vol_sector(uint32_t lba)
{
    if (dv->id == DISK_VOL)
        return disk_sector(lba);
    return lba < BUILTIN_SECTORS ? BUILTIN_IMAGE + lba * 512u : 0;
}

static uint16_t dk_rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t dk_rd32(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24); }

static void vol_mount(vol_t *v)
{
    const uint8_t *b;
    dv = v;
    b = vol_sector(0);
    uint32_t bps, rsv, nfat, nroot, tot, spf;
    dk.ok = 0;
    if (!b || b[510] != 0x55 || b[511] != 0xAA)
        return;
    bps = dk_rd16(b + 11);
    dk.spc = b[13];
    rsv = dk_rd16(b + 14);
    nfat = b[16];
    nroot = dk_rd16(b + 17);
    tot = dk_rd16(b + 19) ? dk_rd16(b + 19) : dk_rd32(b + 32);
    spf = dk_rd16(b + 22);
    if (bps != 512u || !dk.spc || !nfat || !spf || tot > dk.sectors)
        return;
    dk.nfat = nfat;
    dk.spf = spf;
    dk.fat_lba = rsv;
    dk.root_lba = rsv + nfat * spf;
    dk.root_n = (nroot * 32u + 511u) / 512u;
    dk.data_lba = dk.root_lba + dk.root_n;
    if (dk.data_lba >= tot)
        return;
    dk.nclusters = (tot - dk.data_lba) / dk.spc;
    if (dk.nclusters >= 4085u)              /* FAT12 only */
        return;
    dk.ok = 1;
}

static void disk_mount(void)
{
    vol_mount(&vols[BUILTIN_VOL]);
    vol_mount(&vols[DISK_VOL]);
}

int disk_ok(void)
{
    disk_mount();
    return vols[DISK_VOL].ok;
}

static uint32_t fat_next(uint32_t c)
{
    uint32_t off = c + c / 2u, v;
    const uint8_t *s0 = vol_sector(dk.fat_lba + off / 512u), *s1 = vol_sector(dk.fat_lba + (off + 1u) / 512u);
    if (!s0 || !s1)
        return 0xFFFu;
    v = s0[off % 512u] | (uint32_t)s1[(off + 1u) % 512u] << 8;
    return c & 1u ? v >> 4 : v & 0xFFFu;
}

static int cl_ok(uint32_t c) { return c >= 2u && c < dk.nclusters + 2u; }

/* sector k of a chain (the root directory when cluster 0): its number, 0 past the end (sector 0 is never in one) */
static uint32_t chain_lba(uint32_t cluster, uint32_t k)
{
    uint32_t hops;
    if (!cluster)
        return k < dk.root_n ? dk.root_lba + k : 0;
    for (hops = k / dk.spc; hops; hops--) {
        if (!cl_ok(cluster))
            return 0;
        cluster = fat_next(cluster);
    }
    if (!cl_ok(cluster))
        return 0;
    return dk.data_lba + (cluster - 2u) * dk.spc + k % dk.spc;
}
static const uint8_t *chain_sector(uint32_t cluster, uint32_t k)
{
    uint32_t lba = chain_lba(cluster, k);
    return lba ? vol_sector(lba) : 0;
}

uint32_t disk_read(const disk_file_t *f, uint32_t off, void *dst, uint32_t n)
{
    uint8_t *o = dst;
    uint32_t got = 0, cluster = f->cluster, cl_bytes, ci = 0;
    dv = &vols[f->vol & 1u];
    cl_bytes = dk.spc * 512u;
    if (!dk.ok || off >= f->size)
        return 0;
    if (n > f->size - off)
        n = f->size - off;
    while (got < n) {                       /* walk to the cluster that holds off + got */
        uint32_t at = off + got, want = at / cl_bytes, in, k;
        const uint8_t *s;
        while (ci < want) {
            if (!cl_ok(cluster))
                return got;
            cluster = fat_next(cluster);
            ci++;
        }
        if (!cl_ok(cluster))
            return got;
        in = at % cl_bytes;
        s = vol_sector(dk.data_lba + (cluster - 2u) * dk.spc + in / 512u);
        if (!s)
            return got;
        k = 512u - in % 512u;
        if (k > n - got)
            k = n - got;
        memcpy(o + got, s + in % 512u, k);
        got += k;
    }
    return got;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* the entries of a directory, long names assembled; fn(name, entry, arg) returns 1 to stop */
typedef int (*dir_fn)(const char *name, const uint8_t *e, void *arg);
static int dir_walk(uint32_t cluster, dir_fn fn, void *arg)
{
    char lfn[64];
    uint8_t lfn_sum = 0, have_lfn = 0;
    uint32_t k, j;
    const uint8_t *s;
    for (k = 0; (s = chain_sector(cluster, k)) != 0; k++)
        for (j = 0; j < 512u; j += 32u) {
            const uint8_t *e = s + j;
            char name[64];
            int n = 0, i;
            if (e[0] == 0)
                return 0;                   /* the end of the directory */
            if (e[0] == 0xE5) {
                have_lfn = 0;
                continue;
            }
            if ((e[11] & 0x3Fu) == 0x0Fu) { /* a long name part: 13 UTF-16 characters */
                static const uint8_t AT[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
                uint32_t seq = e[0] & 0x1Fu, c;
                if (e[0] & 0x40u) {
                    memset(lfn, 0, sizeof lfn);
                    lfn_sum = e[13];
                    have_lfn = 1;
                }
                if (!seq || seq > 4u || e[13] != lfn_sum)
                    continue;
                for (c = 0; c < 13u; c++) {
                    uint32_t ch = dk_rd16(e + AT[c]), at = (seq - 1u) * 13u + c;
                    if (at < sizeof lfn - 1u && ch != 0xFFFFu)
                        lfn[at] = ch == 0 ? 0 : ch < 128u ? (char)ch : '?';
                }
                continue;
            }
            if (e[11] & 0x08u) {            /* the volume label */
                have_lfn = 0;
                continue;
            }
            if (have_lfn) {                 /* the long name, if its checksum matches the short one */
                uint8_t sum = 0;
                for (i = 0; i < 11; i++)
                    sum = (uint8_t)(((sum & 1u) << 7) + (sum >> 1) + e[i]);
                if (sum == lfn_sum) {
                    for (i = 0; lfn[i] && i < 63; i++)
                        name[n++] = lfn[i];
                }
                have_lfn = 0;
            }
            if (!n) {                       /* the 8.3 name, lower case */
                for (i = 0; i < 8 && e[i] != ' '; i++)
                    name[n++] = lower((char)e[i]);
                if (e[8] != ' ') {
                    name[n++] = '.';
                    for (i = 8; i < 11 && e[i] != ' '; i++)
                        name[n++] = lower((char)e[i]);
                }
            }
            name[n] = 0;
            if (name[0] == '.')             /* ".", "..", and the computer's hidden files (._x, .Trashes...) */
                continue;
            if (fn(name, e, arg))
                return 1;
        }
    return 0;
}

static int name_eq(const char *a, const char *b, int bn)
{
    int i;
    for (i = 0; i < bn; i++)
        if (lower(a[i]) != lower(b[i]) || !a[i])
            return 0;
    return a[bn] == 0;
}

typedef struct {
    const char *want;
    int want_n;
    const uint8_t *found;
} find_t;
static int find_fn(const char *name, const uint8_t *e, void *arg)
{
    find_t *f = arg;
    if (!name_eq(name, f->want, f->want_n))
        return 0;
    f->found = e;
    return 1;
}

static void entry_file(const uint8_t *e, disk_file_t *f)
{
    f->cluster = dk_rd16(e + 26);
    f->dir = (e[11] & 0x10u) != 0;
    f->size = f->dir ? 0 : dk_rd32(e + 28);
}

static int vol_open(vol_t *v, const char *path, disk_file_t *f)
{
    dv = v;
    if (!dk.ok)
        return -1;
    f->cluster = 0;
    f->dir = 1;
    f->size = 0;
    f->vol = dk.id;
    while (*path) {
        find_t ft;
        int n = 0;
        while (*path == '/')
            path++;
        if (!*path)
            break;
        while (path[n] && path[n] != '/')
            n++;
        if (!f->dir)
            return -1;
        ft.want = path;
        ft.want_n = n;
        ft.found = 0;
        dir_walk(f->cluster, find_fn, &ft);
        if (!ft.found)
            return -1;
        entry_file(ft.found, f);
        path += n;
    }
    return 0;
}

int disk_open(const char *path, disk_file_t *f)
{
    disk_mount();
    if (vol_open(&vols[DISK_VOL], path, f) == 0)
        return 0;
    return vol_open(&vols[BUILTIN_VOL], path, f);
}

typedef struct {
    int want, at;
    char *name;
    int max;
    disk_file_t *f;
} nth_t;
static int nth_fn(const char *name, const uint8_t *e, void *arg)
{
    nth_t *t = arg;
    int i;
    if (t->at++ != t->want)
        return 0;
    for (i = 0; name[i] && i < t->max - 1; i++)
        t->name[i] = name[i];
    t->name[i] = 0;
    if (t->f)
        entry_file(e, t->f);
    return 1;
}

int disk_entry(int vol, const char *path, int i, char *name, int max, disk_file_t *f)
{
    disk_file_t d;
    nth_t t;
    disk_mount();
    if (vol_open(&vols[vol & 1], path, &d) != 0 || !d.dir)
        return 0;
    if (f)
        f->vol = (uint8_t)(vol & 1);
    t.want = i;
    t.at = 0;
    t.name = name;
    t.max = max;
    t.f = f;
    return dir_walk(d.cluster, nth_fn, &t);
}

/* ------------------------------------------------------------ disk mode --- */
/* the computer's blocks: read in place, written through the 4 KB sector held in RAM (a write to another sector, a
 * sync, an eject or a pause writes it back: one erase for eight blocks) */
static void wc_flush(void)
{
    if (wc_off < 0 || !wc_dirty)
        return;
    if (memcmp(plat_data(DISK_LO + (uint32_t)wc_off), blk, sizeof blk)) {
        plat_data_erase(DISK_LO + (uint32_t)wc_off);
        plat_data_write(DISK_LO + (uint32_t)wc_off, blk, sizeof blk);
    }
    wc_dirty = 0;
}

static const uint8_t *dm_read(uint32_t lba) { return disk_sector(lba); }

static int dm_write(uint32_t lba, const uint8_t *b)
{
    uint32_t off = lba * 512u, sec = off & ~4095u;
    if (lba >= DISK_SECTORS)
        return -1;
    if ((int32_t)sec != wc_off) {
        wc_flush();
        memcpy(blk, plat_data(DISK_LO + sec), sizeof blk);
        wc_off = (int32_t)sec;
    }
    memcpy(blk + (off & 4095u), b, 512u);
    wc_dirty = 1;
    return 0;
}

static void dm_flush(void)
{
    wc_flush();
    wc_off = -1;
}

/* ------------------------------------------------------- a droplet's file --- */
static void fat_set(uint32_t c, uint32_t v)  /* entry c in every FAT (12 bits, maybe across two sectors) */
{
    uint32_t f, off = c + c / 2u, k;
    for (f = 0; f < dk.nfat; f++)
        for (k = 0; k < 2u; k++) {         /* its two bytes, each in its sector */
            uint32_t at = off + k, lba = dk.fat_lba + f * dk.spf + at / 512u;
            uint8_t sec[512];
            const uint8_t *s = disk_sector(lba);
            if (!s)
                return;
            memcpy(sec, s, 512u);
            if (k == 0)
                sec[at % 512u] = c & 1u ? (uint8_t)((sec[at % 512u] & 0x0Fu) | (v & 0x0Fu) << 4) : (uint8_t)v;
            else
                sec[at % 512u] = c & 1u ? (uint8_t)(v >> 4) : (uint8_t)((sec[at % 512u] & 0xF0u) | (v >> 8 & 0x0Fu));
            dm_write(lba, sec);
        }
}

/* name83: 11 bytes, space padded ("AWAKE   DAT"); the file in directory dir replaced by data (n bytes): 0 = written,
 * -1 no such directory, -2 the directory is full, -3 the disk is full */
static int disk_write_file(const char *dir, const char *name83, const void *data, uint32_t n)
{
    disk_file_t d;
    uint32_t k, j, cl_bytes, need, c, prev = 0, first = 0, got = 0, slot_lba = 0, slot_at = 0, i;
    int found = 0;
    const uint8_t *s;
    uint8_t sec[512];
    disk_mount();
    if (vol_open(&vols[DISK_VOL], dir, &d) != 0 || !d.dir)
        return -1;
    for (k = 0; !found; k++) {              /* its entry, or the first free one */
        uint32_t lba = chain_lba(d.cluster, k);
        int end = 0;
        if (!lba || !(s = disk_sector(lba)))
            break;
        for (j = 0; j < 512u; j += 32u) {
            const uint8_t *e = s + j;
            if (e[0] != 0 && e[0] != 0xE5 && (e[11] & 0x3Fu) != 0x0Fu && !memcmp(e, name83, 11u)) {
                slot_lba = lba;
                slot_at = j;
                found = 1;
                break;
            }
            if ((e[0] == 0 || e[0] == 0xE5) && !slot_lba) {
                slot_lba = lba;
                slot_at = j;
            }
            if (e[0] == 0) {
                end = 1;
                break;
            }
        }
        if (end)
            break;
    }
    if (!slot_lba)
        return -2;
    if (found) {                            /* its old clusters free again */
        c = dk_rd16(disk_sector(slot_lba) + slot_at + 26);
        while (cl_ok(c)) {
            uint32_t nx = fat_next(c);
            fat_set(c, 0);
            c = nx;
        }
    }
    cl_bytes = dk.spc * 512u;
    need = (n + cl_bytes - 1u) / cl_bytes;
    for (c = 2; got < need && c < dk.nclusters + 2u; c++) {   /* free clusters, linked */
        if (fat_next(c) != 0)
            continue;
        fat_set(c, 0xFFFu);
        if (prev)
            fat_set(prev, c);
        else
            first = c;
        prev = c;
        for (i = 0; i < dk.spc; i++) {     /* its sectors */
            uint32_t at = got * cl_bytes + i * 512u, m = at < n ? (n - at > 512u ? 512u : n - at) : 0;
            memset(sec, 0, sizeof sec);
            if (m)
                memcpy(sec, (const uint8_t *)data + at, m);
            dm_write(dk.data_lba + (c - 2u) * dk.spc + i, sec);
        }
        got++;
    }
    if (got < need) {                       /* full: give back what was taken */
        c = first;
        while (cl_ok(c)) {
            uint32_t nx = fat_next(c);
            fat_set(c, 0);
            c = nx;
        }
        dm_flush();
        return -3;
    }
    memcpy(sec, disk_sector(slot_lba), 512u);   /* the entry: name, a file, its first cluster and size */
    memcpy(sec + slot_at, name83, 11u);
    sec[slot_at + 11] = 0x20;
    memset(sec + slot_at + 12, 0, 14u);
    sec[slot_at + 26] = (uint8_t)first;
    sec[slot_at + 27] = (uint8_t)(first >> 8);
    sec[slot_at + 28] = (uint8_t)n;
    sec[slot_at + 29] = (uint8_t)(n >> 8);
    sec[slot_at + 30] = (uint8_t)(n >> 16);
    sec[slot_at + 31] = (uint8_t)(n >> 24);
    dm_write(slot_lba, sec);
    dm_flush();
    return 0;
}

static const plat_disk_t DISK_MODE = {DISK_SECTORS, dm_read, dm_write, dm_flush, "Ripple", "FM-1 disk"};

/* the shipped volume: DISK_IMAGE_RUNS runs of sectors (disk_image.h), everything else zero */
void disk_format_default(void)
{
    uint32_t off, s;
    for (off = DISK_LO; off < DISK_HI; off += 4096u) {
        uint32_t lba0 = (off - DISK_LO) / 512u, r;
        int any = 0;
        memset(blk, 0, sizeof blk);
        for (r = 0; r < DISK_IMAGE_RUNS; r++) {
            uint32_t a = DISK_IMAGE_RUN[r][0], n = DISK_IMAGE_RUN[r][1], src = DISK_IMAGE_RUN[r][2];
            for (s = 0; s < 8u; s++)
                if (lba0 + s >= a && lba0 + s < a + n) {
                    memcpy(blk + s * 512u, DISK_IMAGE + (src + lba0 + s - a) * 512u, 512u);
                    any = 1;
                }
        }
        plat_data_erase(off);
        (void)any;
        plat_data_write(off, blk, sizeof blk);
    }
    wc_off = -1;
    wc_dirty = 0;
    disk_mount();
}
