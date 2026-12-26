/*
 * nv2a_tex_pack.c - see nv2a_tex_pack.h.
 */
#include "nv2a_tex_pack.h"
#include "../d3d/d3d8_swizzle.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* The 64-bit stat on Windows: the default one's st_size is 32 bits, and a
 * pack with an art tier is past 2 GB. */
#ifdef _WIN32
#define pack_seek(f, off) _fseeki64((f), (long long)(off), SEEK_SET)
#define pack_tell(f)      _ftelli64(f)
typedef struct __stat64 pack_stat_t;
#define pack_fstat(f, st) _fstat64(_fileno(f), (st))
#else
#define pack_seek(f, off) fseeko((f), (off_t)(off), SEEK_SET)
#define pack_tell(f)      ftello(f)
typedef struct stat pack_stat_t;
#define pack_fstat(f, st) fstat(fileno(f), (st))
#endif

/* Pack paths are UTF-8 (the menu lists folders through the wide API): on
 * Windows they open through _wfopen, so a user folder under a non-ASCII
 * name works. */
#ifdef _WIN32
static int pack_widen(const char *path, wchar_t *w, int n)
{
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w, n) > 0;
}
#endif

static FILE *pack_fopen(const char *path)
{
#ifdef _WIN32
    wchar_t w[1024];
    return pack_widen(path, w, 1024) ? _wfopen(w, L"rb") : NULL;
#else
    return fopen(path, "rb");
#endif
}

int nv2a_tex_pack_is_file(const char *path)
{
#ifdef _WIN32
    struct __stat64 st;
    wchar_t w[1024];
    return path && *path && pack_widen(path, w, 1024) && !_wstat64(w, &st)
        && (st.st_mode & _S_IFREG);
#else
    struct stat st;
    return path && *path && !stat(path, &st) && S_ISREG(st.st_mode);
#endif
}

static struct nv2a_tex_pack_entry *s_entries;
static unsigned  s_count, s_scale, s_text_scale, s_version;
static unsigned  s_kind_count[XRTP_KIND_COUNT], s_bc1_count, s_bc3_count, s_detile_count;
static unsigned  s_recolour_count;
static unsigned  s_blend_count;
/* nv2a_tex_pack_recolour's output, grown to the largest entry recoloured,
 * freed past NV2A_TEX_PACK_RECOLOUR_KEEP at release; in s_resident. */
static uint32_t *s_recolour_buf;
static size_t    s_recolour_cap;
/* The flip clock (nv2a_tex_pack_flip), the flip of the latest generation
 * bump, and the planes turned volatile. */
static uint32_t  s_flip, s_bump_flip;
static unsigned  s_volatile;
/* The latest find_recolour that found an entry: the full hash it stood
 * for, why it was not taken (NV2A_TEX_PACK_MISS_REFUSED if it was, for a
 * backend that then refuses it) and the entry's kind, so a miss of that
 * hash says why although the miss ring has no plane hash. */
static int       s_rc_set;
static uint64_t  s_rc_hash;
static uint32_t  s_rc_why, s_rc_kind;

/* A recolour entry's palette changes (nv2a_tex_pack_find_recolour). */
struct nv2a_tex_pack_palettes {
    uint64_t last;                /* the palette of its latest upload */
    uint32_t win_flip, win_new;   /* the window's first flip; changes in it */
    uint32_t last_new;            /* the flip of the latest change */
    uint32_t quiet;               /* flips without a change that end it */
    int      vol, any;
};
static uint64_t  s_hits;
static uint64_t  s_top_hits;
static int       s_exact_only;   /* RECOMP_DEBUG=tex_pack_exact */

/* Read entries, most recently used at the head, and their payload bytes. */
static struct nv2a_tex_pack_entry *s_lru_head, *s_lru_tail;
static size_t s_resident, s_resident_max = NV2A_TEX_PACK_RESIDENT_MAX;
static int s_keep;        /* RECOMP_DEBUG=tex_pack_keep */
static uint64_t s_freed;   /* payloads freed for the budget, for the trace */
/* The files as loaded, the base, the edit pack and the stock transcode
 * cache (nv2a_tex_pack_entry.src).
 * A payload is read later, at offsets checked against its file; a pack
 * rebuilt in place since then (a new `enhance hud` or repack while the game
 * runs) would give other bytes there, so a read from a file of another size
 * or mtime is refused and the guest texels go up instead. */
#define PACK_FILES 3u
static char     *s_path[PACK_FILES];
static uint64_t  s_file_size[PACK_FILES];
static long long s_file_mtime[PACK_FILES];
static int       s_file_changed[PACK_FILES];
/* The edit pack each load layers (nv2a_tex_pack_set_edits), kept across
 * loads, and what the last load made of it. */
static char     *s_edits_want;
static int       s_edits_loaded;
static unsigned  s_edits_count, s_edits_replaced;
static char      s_edits_err[128];
/* The stock transcode cache (nv2a_tex_pack_load_stock): an index of its
 * own, loaded and unloaded apart from the pack's. */
static struct nv2a_tex_pack_entry *s_stock;
static unsigned  s_stock_count, s_stock_version;
static unsigned  s_stock_astc[4];
static uint64_t  s_stock_hits, s_stock_top_hits, s_stock_short;

/* What find matches: bit k for kind k, PACK_ON for the whole pack.
 * Kept across unload and load, since the toggles belong to the player,
 * not to the file. Written at a flip and read by the upload on the same
 * walker thread; atomic so a menu reading it on another thread is defined. */
#define PACK_ON   0x80u
#define KINDS_ON  ((1u << XRTP_KIND_COUNT) - 1u)
static atomic_uint s_mask = PACK_ON | KINDS_ON;
static atomic_uint s_gen;

static struct nv2a_tex_pack_miss s_miss[NV2A_TEX_PACK_MISSES];
static unsigned s_miss_n, s_miss_next;
/* Every miss counted, for a reader on another thread (the stats). */
static uint64_t s_miss_total;

/* The menu's copy of the ring (nv2a_tex_pack_snapshot): the ring is the
 * upload path's alone, written without a lock, so another thread reads
 * only this copy, under a spin flag held for one copy of the array. The
 * structs are too wide for a lock-free atomic copy (libatomic on mingw). */
static int s_snap_want;                     /* atomic: users */
static char s_snap_lock;                    /* atomic flag */
static unsigned s_snap_n;
static struct nv2a_tex_pack_miss s_snap[NV2A_TEX_PACK_MISSES];

/* Every cached texture goes up again. Its re-uploads, all within the
 * next flips, are not a palette animation (palette_volatile). */
static void bump_gen(void)
{
    atomic_fetch_add_explicit(&s_gen, 1u, memory_order_relaxed);
    s_bump_flip = s_flip;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* Texels over `levels` levels of w x h, each level halving (floor, min 1):
 * the layout nv2a_tex_texels gives, written out here so the reader has no
 * dependency on the backend-common code. */
static size_t level_texels(uint32_t w, uint32_t h, uint32_t levels)
{
    size_t n = 0;
    uint32_t l;
    for (l = 0; l < levels; l++) {
        n += (size_t)w * h;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return n;
}

/* Levels a w x h chain can have: 1 + floor(log2(max(w, h))). More would
 * repeat 1x1 levels, which D3D11 refuses (the texture draws black) and
 * Metal reports as invalid. */
static uint32_t max_levels(uint32_t w, uint32_t h)
{
    uint32_t m = w > h ? w : h, n = 1;
    while (m >>= 1)
        n++;
    return n;
}

static size_t block_bytes(uint32_t w, uint32_t h, uint32_t levels, uint32_t per_block)
{
    size_t n = 0;
    uint32_t l;
    for (l = 0; l < levels; l++) {
        n += (size_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * per_block;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return n;
}

size_t nv2a_tex_pack_bc3_bytes(uint32_t w, uint32_t h, uint32_t levels)
{
    return block_bytes(w, h, levels, 16u);
}

size_t nv2a_tex_pack_bc1_bytes(uint32_t w, uint32_t h, uint32_t levels)
{
    return block_bytes(w, h, levels, 8u);
}

uint32_t nv2a_tex_pack_astc_side(uint32_t footprint)
{
    static const uint32_t side[4] = {4u, 5u, 6u, 8u};
    return footprint < 4u ? side[footprint] : 0u;
}

size_t nv2a_tex_pack_astc_bytes(uint32_t w, uint32_t h, uint32_t levels, uint32_t side)
{
    size_t n = 0;
    uint32_t l;
    if (!side)
        return 0;
    for (l = 0; l < levels; l++) {
        n += (size_t)((w + side - 1u) / side) * ((h + side - 1u) / side) * 16u;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return n;
}

static void fail(char *err, size_t errlen, const char *msg)
{
    if (err && errlen)
        snprintf(err, errlen, "%s", msg);
}

static void lru_unlink(struct nv2a_tex_pack_entry *e);

/* Frees the held payloads of n entries, out of the LRU and the resident
 * bytes, so the other index's held entries stay as they are. */
static void drop_entries(struct nv2a_tex_pack_entry *entries, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++) {
        struct nv2a_tex_pack_entry *e = &entries[i];
        if (e->data) {
            lru_unlink(e);
            s_resident -= e->bytes;
            free(e->data);
        }
        free(e->pal);
    }
    free(entries);
}

void nv2a_tex_pack_unload(void)
{
    unsigned i;
    drop_entries(s_entries, s_count);
    s_entries = NULL;
    for (i = 0; i < NV2A_TEX_PACK_STOCK; i++) {
        free(s_path[i]);
        s_path[i] = NULL;
        s_file_size[i] = 0;
        s_file_mtime[i] = 0;
        s_file_changed[i] = 0;
    }
    s_edits_loaded = 0;
    s_edits_count = s_edits_replaced = 0;
    s_edits_err[0] = 0;
    s_count = 0;
    s_scale = 0;
    s_text_scale = 0;
    s_version = 0;
    memset(s_kind_count, 0, sizeof s_kind_count);
    s_bc1_count = 0;
    s_detile_count = 0;
    s_recolour_count = 0;
    s_blend_count = 0;
    s_resident -= s_recolour_cap * 4u;
    free(s_recolour_buf);
    s_recolour_buf = NULL;
    s_recolour_cap = 0;
    /* The stock cache's payloads stay held; with none loaded the budget
     * restarts from zero, as before it existed. */
    if (!s_stock_count) {
        s_lru_head = s_lru_tail = NULL;
        s_resident = 0;
        s_freed = 0;
    }
    s_volatile = 0;
    s_rc_set = 0;
    s_bc3_count = 0;
    s_hits = 0;
    s_top_hits = 0;
    memset(s_miss, 0, sizeof s_miss);
    s_miss_n = s_miss_next = 0;
    __atomic_store_n(&s_miss_total, 0, __ATOMIC_RELAXED);
    /* What every hash matches changed (the menu loads or drops a pack at a
     * flip): each backend's texture cache uploads again, as for a toggle. */
    bump_gen();
}

/* One pack file read and checked: its sorted entries (each marked src) and
 * what the header and the file say. */
struct pack_file {
    struct nv2a_tex_pack_entry *entries;
    unsigned  count, version, scale, text_scale;
    uint64_t  size;
    long long mtime;
};

static int pack_parse(const char *path, unsigned src, struct pack_file *out, char *err,
                      size_t errlen)
{
    uint8_t hdr[NV2A_TEX_PACK_HDR];
    uint8_t *index = NULL;
    FILE *f;
    long long size;
    uint64_t index_off;
    uint32_t count, version, scale, text_scale = 0, known = 0, kinds_read = 0;
    unsigned i;
    struct nv2a_tex_pack_entry *entries = NULL;
    const char *why = NULL;

    memset(out, 0, sizeof *out);
    if (!path || !*path) {
        fail(err, errlen, "no path");
        return -1;
    }
    f = pack_fopen(path);
    if (!f) {
        fail(err, errlen, "cannot open");
        return -1;
    }
    if (pack_seek(f, 0) != 0 || fseek(f, 0, SEEK_END) != 0 || (size = pack_tell(f)) < 0) {
        fclose(f);
        fail(err, errlen, "cannot read");
        return -1;
    }
    if ((uint64_t)size < NV2A_TEX_PACK_HDR || pack_seek(f, 0) != 0
            || fread(hdr, 1, sizeof hdr, f) != sizeof hdr) {
        fclose(f);
        fail(err, errlen, "too short for a pack header");
        return -1;
    }
    if (memcmp(hdr, NV2A_TEX_PACK_MAGIC, 4) != 0) {
        fclose(f);
        fail(err, errlen, "not a texture pack (bad magic)");
        return -1;
    }
    version = rd32(hdr + 4);
    count = rd32(hdr + 8);
    scale = rd32(hdr + 12);
    index_off = rd64(hdr + 16);
    if (version >= 2u)
        text_scale = rd32(hdr + 24);
    /* What this version defines, so a v2 file still refuses a world entry
     * or a BC1 payload: a later meaning is never misread. */
    if (version == 2u) {
        known = XRTP_FLAGS_KNOWN_V2;
        kinds_read = 3u;
    } else if (version == 3u) {
        known = XRTP_FLAGS_KNOWN_V3;
        kinds_read = 4u;
    } else if (version == 4u) {
        known = XRTP_FLAGS_KNOWN_V4;
        kinds_read = 4u;
    } else if (version == 5u) {
        known = XRTP_FLAGS_KNOWN_V5;
        kinds_read = 4u;
    } else if (version == 6u) {
        known = XRTP_FLAGS_KNOWN_V6;
        kinds_read = 4u;
    } else if (version == 7u) {
        known = XRTP_FLAGS_KNOWN_V7;
        kinds_read = 4u;
    }
    if (version < 1u || version > NV2A_TEX_PACK_VERSION)
        why = "unsupported pack version";
    /* Zero in v1 and v2's last u32, so a later reader can give them a
     * meaning an older reader refuses instead of misreading. v2 gave the
     * first u32 the text scale; v3 the last the classes, which nothing
     * here depends on. */
    else if (version < 3u && (version == 1u ? rd64(hdr + 24) : rd32(hdr + 28)) != 0)
        why = "non-zero reserved header field";
    else if (count > NV2A_TEX_PACK_MAX_ENTRIES)
        why = "too many entries";
    /* Subtracted, not added: an offset near 2^64 must not wrap past the check. */
    else if (index_off < NV2A_TEX_PACK_HDR || index_off > (uint64_t)size
             || (uint64_t)count * NV2A_TEX_PACK_ENTRY > (uint64_t)size - index_off)
        why = "index outside the file";
    if (why) {
        fclose(f);
        fail(err, errlen, why);
        return -1;
    }
    if (count) {
        index = (uint8_t *)malloc((size_t)count * NV2A_TEX_PACK_ENTRY);
        entries = (struct nv2a_tex_pack_entry *)calloc(count, sizeof *entries);
        if (!index || !entries || pack_seek(f, index_off) != 0
                || fread(index, NV2A_TEX_PACK_ENTRY, count, f) != count) {
            free(index);
            free(entries);
            fclose(f);
            fail(err, errlen, "cannot read the index");
            return -1;
        }
    }
    {
        pack_stat_t st;
        out->mtime = pack_fstat(f, &st) == 0 ? (long long)st.st_mtime : -1;
    }
    fclose(f);
    for (i = 0; i < count && !why; i++) {
        const uint8_t *p = index + (size_t)i * NV2A_TEX_PACK_ENTRY;
        struct nv2a_tex_pack_entry *e = &entries[i];
        e->hash = rd64(p);
        e->width = rd32(p + 8);
        e->height = rd32(p + 12);
        e->levels = rd32(p + 16);
        e->flags = rd32(p + 20);
        e->offset = rd64(p + 24);
        e->src = src;
        if (!e->width || !e->height || e->width > NV2A_TEX_PACK_MAX_DIM
                || e->height > NV2A_TEX_PACK_MAX_DIM || !e->levels
                || e->levels > max_levels(e->width, e->height))
            why = "entry with a bad size";
        else if (version == 1u && e->flags)
            why = "entry with non-zero flags";
        else if (version >= 2u && (e->flags & ~known))
            why = "entry with unknown flags";
        else if (version >= 2u && (e->flags & XRTP_KIND_MASK) >= kinds_read)
            why = "entry with an unknown kind";
        /* Hex tiling breaks a straight-lined image (text, a HUD frame):
         * only the scene's textures carry it. */
        else if ((e->flags & XRTP_FLAG_DETILE_HEX)
                 && (e->flags & XRTP_KIND_MASK) != XRTP_KIND_WORLD)
            why = "detile mark on a non-world entry";
        else if ((e->flags & XRTP_FLAG_BC3) && (e->flags & XRTP_FLAG_BC1))
            why = "entry with two block formats";
        else if ((e->flags & XRTP_FLAG_ASTC) && (e->flags & (XRTP_FLAG_BC3 | XRTP_FLAG_BC1)))
            why = "entry with two block formats";
        else if (!(e->flags & XRTP_FLAG_ASTC) && (e->flags & XRTP_ASTC_MASK))
            why = "ASTC footprint without an ASTC payload";
        else if ((e->flags & XRTP_FLAG_ASTC)
                 && !nv2a_tex_pack_astc_side((e->flags & XRTP_ASTC_MASK) >> XRTP_ASTC_SHIFT))
            why = "entry with an unknown ASTC footprint";
        /* Index pairs are per texel: a block format would blend indices. */
        else if ((e->flags & XRTP_FLAG_RECOLOUR)
                 && (e->flags & (XRTP_FLAG_BC3 | XRTP_FLAG_BC1 | XRTP_FLAG_ASTC)))
            why = "recolour entry with a block format";
        /* D3D11 refuses a block-compressed texture whose top level is not
         * whole blocks; the CLI writes blocks only for such sizes. */
        else if ((e->flags & (XRTP_FLAG_BC3 | XRTP_FLAG_BC1)) && ((e->width | e->height) & 3u))
            why = "block-compressed entry not a multiple of 4";
        else if (i && entries[i - 1].hash >= e->hash)
            why = "index not sorted by hash";
        else {
            e->kind = e->flags & XRTP_KIND_MASK;
            e->bc = (e->flags & XRTP_FLAG_BC3) ? XRTP_BC_3
                  : (e->flags & XRTP_FLAG_BC1) ? XRTP_BC_1
                  : (e->flags & XRTP_FLAG_ASTC) ? XRTP_BC_ASTC : XRTP_BC_NONE;
            e->astc = e->bc == XRTP_BC_ASTC
                    ? nv2a_tex_pack_astc_side((e->flags & XRTP_ASTC_MASK) >> XRTP_ASTC_SHIFT)
                    : 0u;
            e->texels = level_texels(e->width, e->height, e->levels);
            e->bytes = e->bc == XRTP_BC_3 ? nv2a_tex_pack_bc3_bytes(e->width, e->height, e->levels)
                     : e->bc == XRTP_BC_1 ? nv2a_tex_pack_bc1_bytes(e->width, e->height, e->levels)
                     : e->bc == XRTP_BC_ASTC
                         ? nv2a_tex_pack_astc_bytes(e->width, e->height, e->levels, e->astc)
                     :                      e->texels * 4u;
            if (e->offset < NV2A_TEX_PACK_HDR || e->offset > (uint64_t)size
                    || (uint64_t)e->bytes > (uint64_t)size - e->offset)
                why = "entry texels outside the file";
        }
    }
    free(index);
    if (why) {
        free(entries);
        fail(err, errlen, why);
        return -1;
    }
    out->entries = entries;
    out->count = count;
    out->version = version;
    out->scale = scale;
    out->text_scale = text_scale;
    out->size = (uint64_t)size;
    return 0;
}

static char *dup_str(const char *s)
{
    char *d = (char *)malloc(strlen(s) + 1);
    if (d)
        strcpy(d, s);
    return d;
}

/* The base's entries with the edit pack's over them, both sorted by hash:
 * one sorted index, the edit entry kept on a shared hash, so the lookup
 * stays one binary search and answers edits first, then the base. Takes
 * both arrays; NULL when out of memory (both freed). */
static struct nv2a_tex_pack_entry *pack_merge(struct pack_file *b, struct pack_file *e,
                                              unsigned *count, unsigned *replaced)
{
    struct nv2a_tex_pack_entry *m;
    unsigned i = 0, j = 0, n = 0, r = 0;
    size_t total = (size_t)b->count + e->count;

    m = total ? (struct nv2a_tex_pack_entry *)calloc(total, sizeof *m) : NULL;
    if (total && !m) {
        free(b->entries);
        free(e->entries);
        b->entries = e->entries = NULL;
        return NULL;
    }
    while (i < b->count || j < e->count) {
        if (j == e->count || (i < b->count && b->entries[i].hash < e->entries[j].hash))
            m[n++] = b->entries[i++];
        else {
            if (i < b->count && b->entries[i].hash == e->entries[j].hash) {
                i++;
                r++;
            }
            m[n++] = e->entries[j++];
        }
    }
    free(b->entries);
    free(e->entries);
    b->entries = e->entries = NULL;
    *count = n;
    *replaced = r;
    return m;
}

void nv2a_tex_pack_set_edits(const char *path)
{
    free(s_edits_want);
    s_edits_want = path && *path ? dup_str(path) : NULL;
}

const char *nv2a_tex_pack_edits_path(void)
{
    return s_edits_want ? s_edits_want : "";
}

int nv2a_tex_pack_edits_loaded(void)
{
    return s_edits_loaded;
}

unsigned nv2a_tex_pack_edits_count(void)
{
    return s_edits_count;
}

unsigned nv2a_tex_pack_edits_replaced(void)
{
    return s_edits_replaced;
}

const char *nv2a_tex_pack_edits_error(void)
{
    return s_edits_err;
}

int nv2a_tex_pack_load(const char *path, char *err, size_t errlen)
{
    struct pack_file base, edits;
    struct nv2a_tex_pack_entry *entries;
    unsigned i, count, replaced = 0, kinds[XRTP_KIND_COUNT] = {0}, bc1 = 0, bc3 = 0,
             detile = 0, recolour = 0, blend = 0;
    int with_edits = 0;

    nv2a_tex_pack_unload();
    if (pack_parse(path, NV2A_TEX_PACK_BASE, &base, err, errlen) < 0)
        return -1;
    s_path[NV2A_TEX_PACK_BASE] = dup_str(path);
    if (!s_path[NV2A_TEX_PACK_BASE]) {
        free(base.entries);
        fail(err, errlen, "out of memory");
        return -1;
    }
    /* Refused alone: the base is the player's pack whatever its overlay. */
    if (s_edits_want) {
        if (pack_parse(s_edits_want, NV2A_TEX_PACK_EDITS, &edits, s_edits_err,
                       sizeof s_edits_err) == 0) {
            if ((s_path[NV2A_TEX_PACK_EDITS] = dup_str(s_edits_want)) != NULL)
                with_edits = 1;
            else {
                free(edits.entries);
                fail(s_edits_err, sizeof s_edits_err, "out of memory");
            }
        }
    }
    if (with_edits) {
        unsigned n_edits = edits.count;
        count = 0;
        entries = pack_merge(&base, &edits, &count, &replaced);
        if (!entries && (size_t)base.count + n_edits) {   /* both freed */
            nv2a_tex_pack_unload();
            fail(err, errlen, "out of memory");
            return -1;
        }
        s_file_size[NV2A_TEX_PACK_EDITS] = edits.size;
        s_file_mtime[NV2A_TEX_PACK_EDITS] = edits.mtime;
        s_edits_loaded = 1;
        s_edits_count = n_edits;
        s_edits_replaced = replaced;
    } else {
        entries = base.entries;
        count = base.count;
    }
    for (i = 0; i < count; i++) {
        const struct nv2a_tex_pack_entry *e = &entries[i];
        kinds[e->kind]++;
        bc1 += e->bc == XRTP_BC_1 ? 1u : 0u;
        bc3 += e->bc == XRTP_BC_3 ? 1u : 0u;
        detile += (e->flags & XRTP_FLAG_DETILE_HEX) ? 1u : 0u;
        recolour += (e->flags & XRTP_FLAG_RECOLOUR) ? 1u : 0u;
        blend += (e->flags & XRTP_FLAG_MIP_BLEND) ? 1u : 0u;
    }
    s_entries = entries;
    s_count = count;
    s_file_size[NV2A_TEX_PACK_BASE] = base.size;
    s_file_mtime[NV2A_TEX_PACK_BASE] = base.mtime;
    s_scale = base.scale;
    s_version = base.version;
    s_text_scale = base.text_scale ? base.text_scale : base.scale;
    memcpy(s_kind_count, kinds, sizeof kinds);
    s_bc1_count = bc1;
    s_bc3_count = bc3;
    s_detile_count = detile;
    s_recolour_count = recolour;
    s_blend_count = blend;
    bump_gen();
    return (int)count;
}

unsigned nv2a_tex_pack_count(void)
{
    return s_count;
}

unsigned nv2a_tex_pack_scale(void)
{
    return s_scale;
}

unsigned nv2a_tex_pack_version(void)
{
    return s_version;
}

unsigned nv2a_tex_pack_text_scale(void)
{
    return s_text_scale;
}

unsigned nv2a_tex_pack_kind_count(uint32_t kind)
{
    return kind < XRTP_KIND_COUNT ? s_kind_count[kind] : 0;
}

unsigned nv2a_tex_pack_bc1_count(void)
{
    return s_bc1_count;
}

unsigned nv2a_tex_pack_bc3_count(void)
{
    return s_bc3_count;
}

unsigned nv2a_tex_pack_detile_count(void)
{
    return s_detile_count;
}

unsigned nv2a_tex_pack_recolour_count(void)
{
    return s_recolour_count;
}

unsigned nv2a_tex_pack_blend_count(void)
{
    return s_blend_count;
}

uint64_t nv2a_tex_pack_hits(void)
{
    return s_hits;
}

uint64_t nv2a_tex_pack_top_hits(void)
{
    return s_top_hits;
}

void nv2a_tex_pack_count_top_hit(void)
{
    s_top_hits++;
}

void nv2a_tex_pack_set_exact_only(int exact)
{
    s_exact_only = exact;
}

int nv2a_tex_pack_exact_only(void)
{
    return s_exact_only;
}

static void set_mask(unsigned m)
{
    if (atomic_exchange_explicit(&s_mask, m, memory_order_relaxed) != m)
        bump_gen();
}

void nv2a_tex_pack_set_enabled(int on)
{
    unsigned m = atomic_load_explicit(&s_mask, memory_order_relaxed);
    set_mask(on ? m | PACK_ON : m & ~PACK_ON);
}

void nv2a_tex_pack_set_kind_enabled(uint32_t kind, int on)
{
    unsigned m = atomic_load_explicit(&s_mask, memory_order_relaxed);
    if (kind >= XRTP_KIND_COUNT)
        return;
    set_mask(on ? m | (1u << kind) : m & ~(1u << kind));
}

void nv2a_tex_pack_bump_gen(void)
{
    bump_gen();
}

FILE *nv2a_tex_pack_fopen(const char *path)
{
    return pack_fopen(path);
}

uint32_t nv2a_tex_pack_gen(void)
{
    return atomic_load_explicit(&s_gen, memory_order_relaxed);
}

/* The entry of a sorted index for (hash, aspect). */
static struct nv2a_tex_pack_entry *lookup_in(struct nv2a_tex_pack_entry *entries, unsigned n,
                                             uint64_t hash, uint32_t guest_w, uint32_t guest_h)
{
    unsigned lo = 0, hi = n;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (entries[mid].hash < hash)
            lo = mid + 1;
        else if (entries[mid].hash > hash)
            hi = mid;
        else {
            struct nv2a_tex_pack_entry *e = &entries[mid];
            /* The hash covers the bytes, not the shape: a 64x16 and a 32x32
             * texture of the same bytes (a uniform fill) hash alike, so an
             * entry of another aspect is some other texture. */
            if ((uint64_t)e->width * guest_h != (uint64_t)e->height * guest_w)
                return NULL;
            return e;
        }
    }
    return NULL;
}

/* The pack's entry for (hash, aspect) whatever the switches say. */
static struct nv2a_tex_pack_entry *lookup(uint64_t hash, uint32_t guest_w, uint32_t guest_h)
{
    return lookup_in(s_entries, s_count, hash, guest_w, guest_h);
}

/* ---- The stock transcode cache ------------------------------------------ */

void nv2a_tex_pack_unload_stock(void)
{
    if (!s_stock && !s_path[NV2A_TEX_PACK_STOCK])
        return;
    drop_entries(s_stock, s_stock_count);
    s_stock = NULL;
    free(s_path[NV2A_TEX_PACK_STOCK]);
    s_path[NV2A_TEX_PACK_STOCK] = NULL;
    s_file_size[NV2A_TEX_PACK_STOCK] = 0;
    s_file_mtime[NV2A_TEX_PACK_STOCK] = 0;
    s_file_changed[NV2A_TEX_PACK_STOCK] = 0;
    s_stock_count = 0;
    s_stock_version = 0;
    memset(s_stock_astc, 0, sizeof s_stock_astc);
    s_stock_hits = 0;
    s_stock_top_hits = 0;
    s_stock_short = 0;
    /* Uploads it served go up again, from the guest. */
    bump_gen();
}

int nv2a_tex_pack_load_stock(const char *path, char *err, size_t errlen)
{
    struct pack_file f;
    unsigned i;

    nv2a_tex_pack_unload_stock();
    if (pack_parse(path, NV2A_TEX_PACK_STOCK, &f, err, errlen) < 0)
        return -1;
    s_path[NV2A_TEX_PACK_STOCK] = dup_str(path);
    if (!s_path[NV2A_TEX_PACK_STOCK]) {
        free(f.entries);
        fail(err, errlen, "out of memory");
        return -1;
    }
    for (i = 0; i < f.count; i++)
        if (f.entries[i].bc == XRTP_BC_ASTC)
            s_stock_astc[(f.entries[i].flags & XRTP_ASTC_MASK) >> XRTP_ASTC_SHIFT]++;
    s_stock = f.entries;
    s_stock_count = f.count;
    s_stock_version = f.version;
    s_file_size[NV2A_TEX_PACK_STOCK] = f.size;
    s_file_mtime[NV2A_TEX_PACK_STOCK] = f.mtime;
    bump_gen();
    return (int)f.count;
}

unsigned nv2a_tex_pack_stock_count(void)
{
    return s_stock_count;
}

unsigned nv2a_tex_pack_stock_version(void)
{
    return s_stock_version;
}

unsigned nv2a_tex_pack_stock_astc_count(uint32_t footprint)
{
    return footprint < 4u ? s_stock_astc[footprint] : 0u;
}

/* At the guest's own size only: a stock entry is the guest texture in
 * another codec, and the samplers keep the guest's levels and clamps. */
struct nv2a_tex_pack_entry *nv2a_tex_pack_find_stock(uint64_t hash, uint32_t guest_w,
                                                     uint32_t guest_h, uint32_t guest_levels)
{
    struct nv2a_tex_pack_entry *e;
    if (!s_stock_count)
        return NULL;
    e = lookup_in(s_stock, s_stock_count, hash, guest_w, guest_h);
    if (!e || e->width != guest_w || e->height != guest_h || (e->flags & XRTP_FLAG_RECOLOUR))
        return NULL;
    if (e->levels < (guest_levels ? guest_levels : 1u)) {
        s_stock_short++;
        return NULL;
    }
    s_stock_hits++;
    return e;
}

uint64_t nv2a_tex_pack_stock_short(void)
{
    return s_stock_short;
}

uint64_t nv2a_tex_pack_stock_hits(void)
{
    return s_stock_hits;
}

uint64_t nv2a_tex_pack_stock_top_hits(void)
{
    return s_stock_top_hits;
}

void nv2a_tex_pack_count_stock_top_hit(void)
{
    s_stock_top_hits++;
}

/* A plane hash and a full hash are both nv2a_tex_hash values, so one could
 * name the other kind of entry by chance (a uniform fill): find takes no
 * recolour entry and find_recolour only one. */
struct nv2a_tex_pack_entry *nv2a_tex_pack_find(uint64_t hash, uint32_t guest_w,
                                               uint32_t guest_h)
{
    unsigned m = atomic_load_explicit(&s_mask, memory_order_relaxed);
    struct nv2a_tex_pack_entry *e;
    if (!(m & PACK_ON))
        return NULL;
    e = lookup(hash, guest_w, guest_h);
    if (!e || !(m & (1u << e->kind)) || (e->flags & XRTP_FLAG_RECOLOUR))
        return NULL;
    s_hits++;
    return e;
}

int nv2a_tex_pack_holds(uint64_t hash, uint32_t guest_w, uint32_t guest_h)
{
    unsigned m = atomic_load_explicit(&s_mask, memory_order_relaxed);
    struct nv2a_tex_pack_entry *e;
    if (!(m & PACK_ON))
        return 0;
    e = lookup(hash, guest_w, guest_h);
    return e && !(e->flags & XRTP_FLAG_RECOLOUR);
}

void nv2a_tex_pack_flip(void)
{
    size_t i;
    unsigned back = 0;
    s_flip++;
    if (!s_volatile)
        return;
    /* Here and not at the next upload: a plane whose animation stopped may
     * never go up again while its guest copies stay cached, so the bump
     * that brings its recolour back has to come from the clock. */
    for (i = 0; i < s_count; i++) {
        struct nv2a_tex_pack_palettes *p = s_entries[i].pal;
        if (p && p->vol && s_flip - p->last_new >= p->quiet) {
            p->vol = 0;
            /* Each return bumps the generation, which re-uploads every
             * cached texture: a fade that recurs waits twice as long each
             * time before it is recoloured again. */
            if (p->quiet < NV2A_TEX_PACK_RECOLOUR_QUIET_MAX)
                p->quiet *= 2u;
            p->win_flip = s_flip;
            p->win_new = 0;
            s_volatile--;
            back++;
        }
    }
    if (back)
        bump_gen();
}

unsigned nv2a_tex_pack_volatile_count(void)
{
    return s_volatile;
}

/* 1 while e's plane is volatile (NV2A_TEX_PACK_RECOLOUR_BURST). Every
 * upload under a palette other than the last one counts, palettes seen
 * before included: the backends keep one cache slot per texture, so a
 * short palette cycle re-uploads (and would recolour) at every step. */
static int palette_volatile(struct nv2a_tex_pack_entry *e, uint64_t palette_hash)
{
    struct nv2a_tex_pack_palettes *p = e->pal;
    if (!p) {
        /* Without the record the plane is recoloured as if never volatile. */
        if (!(p = e->pal = (struct nv2a_tex_pack_palettes *)calloc(1, sizeof *p)))
            return 0;
        p->win_flip = s_flip;
        p->quiet = NV2A_TEX_PACK_RECOLOUR_QUIET;
    }
    if (p->any && p->last == palette_hash)
        return p->vol;
    p->any = 1;
    p->last = palette_hash;
    p->last_new = s_flip;
    if (s_flip - p->win_flip >= NV2A_TEX_PACK_RECOLOUR_WINDOW) {
        p->win_flip = s_flip;
        p->win_new = 0;
    }
    /* The flips after a bump re-upload every cached copy at once, each
     * texture of the plane under its own palette: not an animation. */
    if (s_flip - s_bump_flip > 2u)
        p->win_new++;
    if (!p->vol && p->win_new > NV2A_TEX_PACK_RECOLOUR_BURST) {
        p->vol = 1;
        s_volatile++;
        /* Its palettes so far went up recoloured: up again from the guest,
         * or a cycle would flicker between the two. */
        bump_gen();
    }
    return p->vol;
}

struct nv2a_tex_pack_entry *nv2a_tex_pack_find_recolour(uint64_t plane_hash,
                                                        uint64_t palette_hash,
                                                        uint32_t guest_w, uint32_t guest_h)
{
    unsigned m = atomic_load_explicit(&s_mask, memory_order_relaxed);
    struct nv2a_tex_pack_entry *e;
    if (!s_recolour_count)
        return NULL;
    e = lookup(plane_hash, guest_w, guest_h);
    if (!e || !(e->flags & XRTP_FLAG_RECOLOUR))
        return NULL;
    s_rc_set = 1;
    s_rc_hash = plane_hash ^ palette_hash * 31u;
    s_rc_kind = e->kind;
    s_rc_why = !(m & PACK_ON)                 ? NV2A_TEX_PACK_MISS_PACK_OFF
             : !(m & (1u << e->kind))         ? NV2A_TEX_PACK_MISS_KIND_OFF
             : palette_volatile(e, palette_hash) ? NV2A_TEX_PACK_MISS_VOLATILE
             :                                  NV2A_TEX_PACK_MISS_REFUSED;
    if (s_rc_why != NV2A_TEX_PACK_MISS_REFUSED)
        return NULL;
    s_hits++;
    return e;
}

/* (a * (255 - w) + b * w + 127) / 255 per byte, red and blue in one word
 * and alpha and green in another: each lane's sum is at most 255 * 255, so
 * the lanes never carry into each other. t / 255 rounded is
 * (t + 128 + ((t + 128) >> 8)) >> 8, exact over that range (tests/tex_pack
 * checks every sum). w = 0 gives a, 255 gives b, so a 1x entry with w = 0
 * reproduces the guest decode exactly. */
static uint32_t lerp_argb(uint32_t a, uint32_t b, uint32_t w)
{
    uint32_t iw = 255u - w;
    uint32_t rb = (a & 0x00FF00FFu) * iw + (b & 0x00FF00FFu) * w + 0x00800080u;
    uint32_t ag = ((a >> 8) & 0x00FF00FFu) * iw + ((b >> 8) & 0x00FF00FFu) * w + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    ag = (ag + ((ag >> 8) & 0x00FF00FFu)) & 0xFF00FF00u;
    return rb | ag;
}

/* Same as nv2a_backend_common.h's NV2A_TEX_MAGENTA, which this reader does
 * not include. */
#define RECOLOUR_MAGENTA 0xFFFF00FFu

void nv2a_tex_pack_recolour_texels(const uint32_t *idx, size_t n, const uint32_t *pal,
                                   uint32_t pal_len, uint32_t *out)
{
    size_t i;
    if (!pal)
        pal_len = 0;
    for (i = 0; i < n; i++) {
        uint32_t v = idx[i], i0 = v & 0xFFu, i1 = (v >> 8) & 0xFFu, w = (v >> 16) & 0xFFu;
        uint32_t c0 = i0 < pal_len ? pal[i0] : RECOLOUR_MAGENTA;
        uint32_t c1 = i1 < pal_len ? pal[i1] : RECOLOUR_MAGENTA;
        out[i] = c0 == c1 || w == 0 ? c0 : w == 255u ? c1 : lerp_argb(c0, c1, w);
    }
}

const uint32_t *nv2a_tex_pack_recolour(struct nv2a_tex_pack_entry *e, const uint32_t *pal,
                                       uint32_t pal_len)
{
    const uint32_t *idx;
    if (!e || !(e->flags & XRTP_FLAG_RECOLOUR) || !(idx = nv2a_tex_pack_texels(e)))
        return NULL;
    if (e->texels > s_recolour_cap) {
        uint32_t *p = (uint32_t *)realloc(s_recolour_buf, e->texels * 4u);
        if (!p)
            return NULL;
        s_resident += (e->texels - s_recolour_cap) * 4u;
        s_recolour_buf = p;
        s_recolour_cap = e->texels;
    }
    nv2a_tex_pack_recolour_texels(idx, e->texels, pal, pal_len, s_recolour_buf);
    return s_recolour_buf;
}

static void lru_unlink(struct nv2a_tex_pack_entry *e)
{
    if (e->lru_prev)
        e->lru_prev->lru_next = e->lru_next;
    else
        s_lru_head = e->lru_next;
    if (e->lru_next)
        e->lru_next->lru_prev = e->lru_prev;
    else
        s_lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void lru_push(struct nv2a_tex_pack_entry *e)
{
    e->lru_prev = NULL;
    e->lru_next = s_lru_head;
    if (s_lru_head)
        s_lru_head->lru_prev = e;
    else
        s_lru_tail = e;
    s_lru_head = e;
}

size_t nv2a_tex_pack_resident_bytes(void)
{
    return s_resident;
}

void nv2a_tex_pack_set_resident_max(size_t bytes)
{
    s_resident_max = bytes;
}

/* Said for the first four failures only: the guest texels are uploaded
 * instead, and the next upload tries again. */
static void read_failed(const struct nv2a_tex_pack_entry *e)
{
    static unsigned said;
    if (said++ < 4)
        fprintf(stderr, "[ENHANCE] textures.%s: cannot read entry %016llX from %s\n",
                e->src == NV2A_TEX_PACK_STOCK ? "stock" : "pack",
                (unsigned long long)e->hash,
                e->src < PACK_FILES && s_path[e->src] ? s_path[e->src] : "?");
}

const uint32_t *nv2a_tex_pack_texels(struct nv2a_tex_pack_entry *e)
{
    FILE *f;
    uint32_t *data;
    if (!e)
        return NULL;
    if (e->data) {
        if (s_lru_head != e) {
            lru_unlink(e);
            lru_push(e);
        }
        return e->data;
    }
    if (e->src >= PACK_FILES || s_file_changed[e->src])
        return NULL;
    /* Opened before anything is freed: a pack that cannot be read keeps
     * what is held. */
    f = s_path[e->src] ? pack_fopen(s_path[e->src]) : NULL;
    if (!f) {
        read_failed(e);
        return NULL;
    }
    {
        pack_stat_t st;
        long long size = fseek(f, 0, SEEK_END) == 0 ? (long long)pack_tell(f) : -1;
        long long mtime = pack_fstat(f, &st) == 0 ? (long long)st.st_mtime : -1;
        if (size < 0 || (uint64_t)size != s_file_size[e->src]
                || mtime != s_file_mtime[e->src]) {
            fprintf(stderr, "[ENHANCE] textures.%s: %s changed since it was loaded; "
                            "entries not held go up from the guest until it is loaded again\n",
                    e->src == NV2A_TEX_PACK_EDITS   ? "edits"
                    : e->src == NV2A_TEX_PACK_STOCK ? "stock" : "pack", s_path[e->src]);
            s_file_changed[e->src] = 1;
            fclose(f);
            return NULL;
        }
    }
    /* Freed before the read, so the peak stays at the budget. A freed
     * entry's GPU copy stays in the backend's cache; this one is read again
     * only when that cache uploads it again. */
    while (s_lru_tail && s_resident + e->bytes > s_resident_max) {
        struct nv2a_tex_pack_entry *old = s_lru_tail;
        lru_unlink(old);
        s_resident -= old->bytes;
        free(old->data);
        old->data = NULL;
        s_freed++;
    }
    /* bytes is a multiple of 4 every way: texels * 4, or 8 or 16 per block. */
    data = (uint32_t *)malloc(e->bytes);
    if (!data || pack_seek(f, e->offset) != 0 || fread(data, 1u, e->bytes, f) != e->bytes) {
        read_failed(e);
        fclose(f);
        free(data);
        return NULL;
    }
    fclose(f);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    if (!e->bc) {   /* blocks are bytes in GPU order: never swapped */
        size_t i;
        for (i = 0; i < e->texels; i++) {
            uint32_t v = data[i];
            data[i] = (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
        }
    }
#endif
    e->data = data;
    s_resident += e->bytes;
    lru_push(e);
    return data;
}

void nv2a_tex_pack_set_keep(int keep)
{
    s_keep = keep;
}

void nv2a_tex_pack_release(struct nv2a_tex_pack_entry *e)
{
    /* A recolour entry's payload serves each palette of its plane: the hub
     * swaps 7 on one plane within 30 flips, and each would read it again.
     * The buffer its texels went up from is done with: a large one is not
     * kept for the next. */
    if (e && (e->flags & XRTP_FLAG_RECOLOUR)
            && s_recolour_cap * 4u > NV2A_TEX_PACK_RECOLOUR_KEEP) {
        s_resident -= s_recolour_cap * 4u;
        free(s_recolour_buf);
        s_recolour_buf = NULL;
        s_recolour_cap = 0;
    }
    if (!e || !e->data || s_keep || (e->flags & XRTP_FLAG_RECOLOUR))
        return;
    lru_unlink(e);
    s_resident -= e->bytes;
    free(e->data);
    e->data = NULL;
}

/* ---- Misses ------------------------------------------------------------- */

void nv2a_tex_pack_miss(uint64_t hash, uint32_t w, uint32_t h, uint32_t color,
                        uint32_t levels)
{
    struct nv2a_tex_pack_miss *m;
    const struct nv2a_tex_pack_entry *e = lookup(hash, w, h);
    unsigned mask = atomic_load_explicit(&s_mask, memory_order_relaxed);
    uint32_t why = NV2A_TEX_PACK_MISS_ABSENT;
    unsigned i;

    __atomic_add_fetch(&s_miss_total, 1, __ATOMIC_RELAXED);
    /* The pack holds it but it did not go up: switched off, or the backend
     * could not use it (a device without BC3, a texture too large, a
     * failed read). The trace says which, so an owner does not rebuild a
     * pack that is fine. */
    if (e)
        why = !(mask & PACK_ON)              ? NV2A_TEX_PACK_MISS_PACK_OFF
            : !(mask & (1u << e->kind))      ? NV2A_TEX_PACK_MISS_KIND_OFF
            :                                  NV2A_TEX_PACK_MISS_REFUSED;
    /* A P8 texture whose plane's recolour entry was found just before. */
    else if (s_rc_set && s_rc_hash == hash)
        why = s_rc_why;
    for (i = 0; i < s_miss_n; i++) {
        m = &s_miss[i];
        if (m->hash == hash && m->width == w && m->height == h && m->color == color) {
            m->count++;
            m->why = why;
            return;
        }
    }
    /* Full: the oldest distinct miss gives way. A texture still in use
     * misses again on its next upload and comes back. */
    m = &s_miss[s_miss_next];
    s_miss_next = (s_miss_next + 1u) % NV2A_TEX_PACK_MISSES;
    if (s_miss_n < NV2A_TEX_PACK_MISSES)
        s_miss_n++;
    m->hash = hash;
    m->width = w;
    m->height = h;
    m->color = color;
    m->levels = levels;
    m->count = 1;
    m->why = why;
    m->kind = e ? e->kind : (s_rc_set && s_rc_hash == hash) ? s_rc_kind : 0;
    /* What a pack can hold: the texture dump writes the decoded texels of
     * any swizzled or DXT upload, palette or mips included, under this very
     * hash. A linear upload is a render target or a movie frame, which a
     * pack leaves out. */
    m->candidate = d3d8_format_is_swizzled(color) || d3d8_format_dxt_block_bytes(color);
}

static int miss_cmp(const void *a, const void *b)
{
    const struct nv2a_tex_pack_miss *x = (const struct nv2a_tex_pack_miss *)a;
    const struct nv2a_tex_pack_miss *y = (const struct nv2a_tex_pack_miss *)b;
    if (x->count != y->count)
        return x->count < y->count ? 1 : -1;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

unsigned nv2a_tex_pack_misses(struct nv2a_tex_pack_miss *out, unsigned n)
{
    struct nv2a_tex_pack_miss all[NV2A_TEX_PACK_MISSES];
    unsigned k = s_miss_n;
    if (!out || !n)
        return 0;
    memcpy(all, s_miss, sizeof(all[0]) * k);
    qsort(all, k, sizeof all[0], miss_cmp);
    if (n > k)
        n = k;
    memcpy(out, all, sizeof(all[0]) * n);
    return n;
}

uint64_t nv2a_tex_pack_miss_total(void)
{
    return __atomic_load_n(&s_miss_total, __ATOMIC_RELAXED);
}

void nv2a_tex_pack_snapshot_want(int on)
{
    __atomic_add_fetch(&s_snap_want, on ? 1 : -1, __ATOMIC_RELAXED);
}

void nv2a_tex_pack_snapshot(void)
{
    struct nv2a_tex_pack_miss m[NV2A_TEX_PACK_MISSES];
    unsigned n;

    if (__atomic_load_n(&s_snap_want, __ATOMIC_RELAXED) <= 0)
        return;
    n = nv2a_tex_pack_misses(m, NV2A_TEX_PACK_MISSES);
    /* A reader inside: this flip keeps the last copy, the next one takes it. */
    if (__atomic_test_and_set(&s_snap_lock, __ATOMIC_ACQUIRE))
        return;
    memcpy(s_snap, m, n * sizeof m[0]);
    s_snap_n = n;
    __atomic_clear(&s_snap_lock, __ATOMIC_RELEASE);
}

unsigned nv2a_tex_pack_misses_snapshot(struct nv2a_tex_pack_miss *out, unsigned n)
{
    unsigned k;

    if (!out || !n)
        return 0;
    /* The writer holds it for one memcpy of a few KB. */
    while (__atomic_test_and_set(&s_snap_lock, __ATOMIC_ACQUIRE))
        ;
    k = s_snap_n < n ? s_snap_n : n;
    memcpy(out, s_snap, k * sizeof out[0]);
    __atomic_clear(&s_snap_lock, __ATOMIC_RELEASE);
    return k;
}

static const char *fmt_name(uint32_t color, char *buf, size_t len)
{
    switch (color) {
    case 0x0C: return "DXT1";
    case 0x0E: return "DXT3";
    case 0x0F: return "DXT5";
    default:
        snprintf(buf, len, "fmt%02X", color & 0xFFu);
        return buf;
    }
}

/* " (text off)" and the like, or "" for a texture the pack lacks. */
static const char *why_name(const struct nv2a_tex_pack_miss *m)
{
    static const char *const kind_off[XRTP_KIND_COUNT] = {
        " (art off)", " (font off)", " (text off)", " (world off)",
    };
    switch (m->why) {
    case NV2A_TEX_PACK_MISS_PACK_OFF: return " (pack off)";
    case NV2A_TEX_PACK_MISS_KIND_OFF:
        return m->kind < XRTP_KIND_COUNT ? kind_off[m->kind] : " (kind off)";
    case NV2A_TEX_PACK_MISS_REFUSED:  return " (entry refused)";
    case NV2A_TEX_PACK_MISS_VOLATILE: return " (palette volatile)";
    default:                          return "";
    }
}

void nv2a_tex_pack_print_misses(void)
{
    struct nv2a_tex_pack_miss m[NV2A_TEX_PACK_MISSES];
    unsigned n = nv2a_tex_pack_misses(m, NV2A_TEX_PACK_MISSES), i;
    char buf[16];
    /* Not a miss: the budget's state rides on the miss trace, the one
     * tex_pack report the backends print (every 600 flips). */
    fprintf(stderr, "[TEXPACK] resident %zu KB of %zu KB, %llu freed\n", s_resident >> 10,
            s_resident_max >> 10, (unsigned long long)s_freed);
    for (i = 0; i < n; i++)
        fprintf(stderr, "[TEXPACK] miss %016llX %ux%u %s x%u %s%s\n",
                (unsigned long long)m[i].hash, m[i].width, m[i].height,
                fmt_name(m[i].color, buf, sizeof buf), m[i].count,
                m[i].candidate ? "candidate" : "linear", why_name(&m[i]));
}
