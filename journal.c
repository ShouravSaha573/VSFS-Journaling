#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- FS constants (match mkfs.c / validator.c) ---- */
#define FS_MAGIC            0x56534653U /* "VSFS" */
#define BLOCK_SIZE          4096U
#define INODE_SIZE           128U
#define JOURNAL_BLOCK_IDX      1U
#define JOURNAL_BLOCKS        16U
#define INODE_BLOCKS           2U
#define DATA_BLOCKS           64U
#define INODE_BMAP_IDX       (JOURNAL_BLOCK_IDX + JOURNAL_BLOCKS) /* 17 */
#define DATA_BMAP_IDX        (INODE_BMAP_IDX + 1U)                /* 18 */
#define INODE_START_IDX      (DATA_BMAP_IDX + 1U)                 /* 19 */
#define DATA_START_IDX       (INODE_START_IDX + INODE_BLOCKS)     /* 21 */
#define TOTAL_BLOCKS         (DATA_START_IDX + DATA_BLOCKS)       /* 85 */
#define DIRECT_POINTERS        8U
#define NAME_LEN              28
#define DEFAULT_IMAGE     "vsfs.img"

/* ---- Journal constants (match PDF) ---- */
#define JOURNAL_MAGIC     0x4A524E4CU /* "JRNL" */
#define REC_DATA          1U
#define REC_COMMIT        2U

struct superblock {
    uint32_t magic;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;

    uint32_t journal_block;
    uint32_t inode_bitmap;
    uint32_t data_bitmap;
    uint32_t inode_start;
    uint32_t data_start;

    uint8_t _pad[128 - 9 * 4];
};

struct inode {
    uint16_t type;   /* 0=free, 1=file, 2=dir */
    uint16_t links;
    uint32_t size;
    uint32_t direct[DIRECT_POINTERS];
    uint32_t ctime;
    uint32_t mtime;
    uint8_t _pad[128 - (2 + 2 + 4 + DIRECT_POINTERS * 4 + 4 + 4)];
};

struct dirent {
    uint32_t inode;
    char name[NAME_LEN];
};

struct journal_header {
    uint32_t magic;
    uint32_t nbytes_used;
};

struct rec_header {
    uint16_t type;
    uint16_t size; /* total record size */
};

_Static_assert(sizeof(struct superblock) == 128, "superblock must be 128 bytes");
_Static_assert(sizeof(struct inode) == 128, "inode must be 128 bytes");
_Static_assert(sizeof(struct dirent) == 32, "dirent must be 32 bytes");
_Static_assert(sizeof(struct journal_header) == 8, "journal_header must be 8 bytes");
_Static_assert(sizeof(struct rec_header) == 4, "rec_header must be 4 bytes");

/* ----------------- helpers ----------------- */
static void die(const char *msg) { perror(msg); exit(EXIT_FAILURE); }
static void die_msg(const char *msg) { fprintf(stderr, "%s\n", msg); exit(EXIT_FAILURE); }

static void pread_all(int fd, void *buf, size_t count, off_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        ssize_t r = pread(fd, p + done, count - done, off + (off_t)done);
        if (r < 0) { if (errno == EINTR) continue; die("pread"); }
        if (r == 0) die_msg("Unexpected EOF");
        done += (size_t)r;
    }
}
static void pwrite_all(int fd, const void *buf, size_t count, off_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        ssize_t w = pwrite(fd, p + done, count - done, off + (off_t)done);
        if (w < 0) { if (errno == EINTR) continue; die("pwrite"); }
        done += (size_t)w;
    }
}

static void read_block(int fd, uint32_t block_no, void *block_out) {
    if (block_no >= TOTAL_BLOCKS) die_msg("read_block: out of range");
    pread_all(fd, block_out, BLOCK_SIZE, (off_t)block_no * BLOCK_SIZE);
}
static void write_block(int fd, uint32_t block_no, const void *block_in) {
    if (block_no >= TOTAL_BLOCKS) die_msg("write_block: out of range");
    pwrite_all(fd, block_in, BLOCK_SIZE, (off_t)block_no * BLOCK_SIZE);
}

static off_t journal_base_off(void) { return (off_t)JOURNAL_BLOCK_IDX * (off_t)BLOCK_SIZE; }
static uint32_t journal_capacity_bytes(void) { return JOURNAL_BLOCKS * BLOCK_SIZE; }

static void journal_read_header(int fd, struct journal_header *jh) {
    pread_all(fd, jh, sizeof(*jh), journal_base_off());
}
static void journal_write_header(int fd, const struct journal_header *jh) {
    pwrite_all(fd, jh, sizeof(*jh), journal_base_off());
}

static int journal_exists(int fd, struct journal_header *out) {
    struct journal_header jh;
    journal_read_header(fd, &jh);
    if (jh.magic != JOURNAL_MAGIC) return 0;
    if (jh.nbytes_used < sizeof(struct journal_header) || jh.nbytes_used > journal_capacity_bytes()) return 0;
    if (out) *out = jh;
    return 1;
}

static void journal_init(int fd) {
    uint8_t zero[BLOCK_SIZE];
    memset(zero, 0, sizeof(zero));
    for (uint32_t b = 0; b < JOURNAL_BLOCKS; b++) write_block(fd, JOURNAL_BLOCK_IDX + b, zero);

    struct journal_header jh;
    jh.magic = JOURNAL_MAGIC;
    jh.nbytes_used = (uint32_t)sizeof(struct journal_header);
    journal_write_header(fd, &jh);
}

static void bitmap_set(uint8_t *bm, uint32_t idx) { bm[idx / 8U] |= (uint8_t)(1U << (idx % 8U)); }
static int bitmap_test(const uint8_t *bm, uint32_t idx) { return (bm[idx / 8U] >> (idx % 8U)) & 1U; }

static int32_t find_free_inode(const uint8_t *inode_bm, uint32_t inode_count) {
    for (uint32_t i = 1; i < inode_count; i++) if (!bitmap_test(inode_bm, i)) return (int32_t)i;
    return -1;
}

/* -------- Replay committed journal into cache (so multi-create works) -------- */
struct pending_data { uint32_t block_no; uint8_t data[BLOCK_SIZE]; };

struct block_cache_entry { uint32_t block_no; uint8_t data[BLOCK_SIZE]; };

static int cache_find(struct block_cache_entry *cache, size_t n, uint32_t block_no) {
    for (size_t i = 0; i < n; i++) if (cache[i].block_no == block_no) return (int)i;
    return -1;
}

static void replay_committed_to_cache(int fd, struct block_cache_entry *cache, size_t ncache) {
    struct journal_header jh;
    if (!journal_exists(fd, &jh)) return;

    uint32_t off = (uint32_t)sizeof(struct journal_header);
    struct pending_data *pending = NULL;
    size_t pending_len = 0, pending_cap = 0;

    while (off + sizeof(struct rec_header) <= jh.nbytes_used) {
        struct rec_header rh;
        pread_all(fd, &rh, sizeof(rh), journal_base_off() + off);

        if (rh.size < sizeof(struct rec_header)) break;
        if (off + rh.size > jh.nbytes_used) break;

        if (rh.type == REC_DATA) {
            uint16_t expected = (uint16_t)(sizeof(struct rec_header) + sizeof(uint32_t) + BLOCK_SIZE);
            if (rh.size != expected) break;

            struct pending_data item;
            pread_all(fd, &item.block_no, sizeof(item.block_no),
                      journal_base_off() + off + sizeof(struct rec_header));
            pread_all(fd, item.data, BLOCK_SIZE,
                      journal_base_off() + off + sizeof(struct rec_header) + sizeof(uint32_t));

            if (pending_len == pending_cap) {
                size_t newcap = pending_cap ? pending_cap * 2 : 8;
                struct pending_data *tmp = realloc(pending, newcap * sizeof(*pending));
                if (!tmp) die("realloc");
                pending = tmp;
                pending_cap = newcap;
            }
            pending[pending_len++] = item;

        } else if (rh.type == REC_COMMIT) {
            if (rh.size != sizeof(struct rec_header)) break;

            for (size_t i = 0; i < pending_len; i++) {
                int idx = cache_find(cache, ncache, pending[i].block_no);
                if (idx >= 0) memcpy(cache[idx].data, pending[i].data, BLOCK_SIZE);
            }
            pending_len = 0;
        } else {
            break;
        }

        off += rh.size;
    }

    free(pending);
}

/* ----------------- journal append ----------------- */
static uint32_t data_record_size(void) { return (uint32_t)(sizeof(struct rec_header) + sizeof(uint32_t) + BLOCK_SIZE); }
static uint32_t commit_record_size(void) { return (uint32_t)sizeof(struct rec_header); }

static void journal_append_data(int fd, struct journal_header *jh, uint32_t home_block_no, const uint8_t block_img[BLOCK_SIZE]) {
    struct rec_header rh;
    rh.type = (uint16_t)REC_DATA;
    rh.size = (uint16_t)data_record_size();

    uint32_t off = jh->nbytes_used;
    pwrite_all(fd, &rh, sizeof(rh), journal_base_off() + off);
    off += (uint32_t)sizeof(rh);
    pwrite_all(fd, &home_block_no, sizeof(home_block_no), journal_base_off() + off);
    off += (uint32_t)sizeof(home_block_no);
    pwrite_all(fd, block_img, BLOCK_SIZE, journal_base_off() + off);
    off += BLOCK_SIZE;

    jh->nbytes_used = off;
}

static void journal_append_commit(int fd, struct journal_header *jh) {
    struct rec_header rh;
    rh.type = (uint16_t)REC_COMMIT;
    rh.size = (uint16_t)commit_record_size();

    uint32_t off = jh->nbytes_used;
    pwrite_all(fd, &rh, sizeof(rh), journal_base_off() + off);
    off += (uint32_t)sizeof(rh);
    jh->nbytes_used = off;
}

/* ----------------- inode table helpers ----------------- */
static void load_inode_from_table(const struct block_cache_entry *inode_blocks, size_t ninode_blocks,
                                 uint32_t inode_start, uint32_t inum, struct inode *out) {
    uint32_t byte_off = inum * INODE_SIZE;
    uint32_t blk_index = byte_off / BLOCK_SIZE;
    uint32_t inblk_off = byte_off % BLOCK_SIZE;
    uint32_t abs_blk = inode_start + blk_index;

    for (size_t i = 0; i < ninode_blocks; i++) {
        if (inode_blocks[i].block_no == abs_blk) {
            memcpy(out, inode_blocks[i].data + inblk_off, sizeof(struct inode));
            return;
        }
    }
    die_msg("internal: inode block not in cache");
}

static void store_inode_to_table(struct block_cache_entry *inode_blocks, size_t ninode_blocks,
                                 uint32_t inode_start, uint32_t inum, const struct inode *in) {
    uint32_t byte_off = inum * INODE_SIZE;
    uint32_t blk_index = byte_off / BLOCK_SIZE;
    uint32_t inblk_off = byte_off % BLOCK_SIZE;
    uint32_t abs_blk = inode_start + blk_index;

    for (size_t i = 0; i < ninode_blocks; i++) {
        if (inode_blocks[i].block_no == abs_blk) {
            memcpy(inode_blocks[i].data + inblk_off, in, sizeof(struct inode));
            return;
        }
    }
    die_msg("internal: inode block not in cache");
}

static int name_fits(const char *name) {
    size_t len = strlen(name);
    return len > 0 && len < NAME_LEN;
}

/* ----------------- create ----------------- */
static void do_create(const char *image_path, const char *name) {
    if (!name_fits(name)) die_msg("Error: name must be 1..27 characters.");

    int fd = open(image_path, O_RDWR);
    if (fd < 0) die("open");

    struct superblock sb;
    read_block(fd, 0, &sb);
    if (sb.magic != FS_MAGIC || sb.block_size != BLOCK_SIZE || sb.total_blocks != TOTAL_BLOCKS) {
        die_msg("Error: invalid filesystem image.");
    }

    struct journal_header jh;
    if (!journal_exists(fd, &jh)) {
        journal_init(fd);
        journal_read_header(fd, &jh);
    }

    struct block_cache_entry cache[5];
    size_t ncache = 0;

    cache[ncache].block_no = sb.inode_bitmap;
    read_block(fd, cache[ncache].block_no, cache[ncache].data);
    ncache++;

    for (uint32_t i = 0; i < INODE_BLOCKS; i++) {
        cache[ncache].block_no = sb.inode_start + i;
        read_block(fd, cache[ncache].block_no, cache[ncache].data);
        ncache++;
    }

    replay_committed_to_cache(fd, cache, ncache);

    struct inode root;
    load_inode_from_table(&cache[1], INODE_BLOCKS, sb.inode_start, 0, &root);
    if (root.type != 2) die_msg("Error: root inode is not a directory.");
    if (root.direct[0] == 0) die_msg("Error: root directory has no data block.");
    uint32_t root_dir_blk = root.direct[0];

    cache[ncache].block_no = root_dir_blk;
    read_block(fd, cache[ncache].block_no, cache[ncache].data);
    ncache++;

    replay_committed_to_cache(fd, cache, ncache);

    uint8_t *inode_bm = cache[0].data;
    struct block_cache_entry *inode_blocks = &cache[1];
    uint8_t *rootdir_block = cache[ncache - 1].data;

    int32_t new_inum = find_free_inode(inode_bm, sb.inode_count);
    if (new_inum < 0) die_msg("Error: no free inodes left.");

    struct dirent *ents = (struct dirent *)rootdir_block;
    uint32_t nents = BLOCK_SIZE / sizeof(struct dirent);
    int free_slot = -1;

    for (uint32_t i = 0; i < nents; i++) {
        if (ents[i].inode == 0 && ents[i].name[0] == '\0') {
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (strncmp(ents[i].name, name, NAME_LEN) == 0) {
            die_msg("Error: file name already exists.");
        }
    }
    if (free_slot < 0) die_msg("Error: no free dirent slot in root directory block.");

    bitmap_set(inode_bm, (uint32_t)new_inum);

    uint32_t now = (uint32_t)time(NULL);
    struct inode newi;
    memset(&newi, 0, sizeof(newi));
    newi.type = 1;
    newi.links = 1;
    newi.size = 0;
    newi.ctime = now;
    newi.mtime = now;

    store_inode_to_table(inode_blocks, INODE_BLOCKS, sb.inode_start, (uint32_t)new_inum, &newi);

    uint32_t needed_size = (uint32_t)((free_slot + 1) * (int)sizeof(struct dirent));
    if (needed_size > root.size) root.size = needed_size;
    root.mtime = now;
    store_inode_to_table(inode_blocks, INODE_BLOCKS, sb.inode_start, 0, &root);

    ents[free_slot].inode = (uint32_t)new_inum;
    memset(ents[free_slot].name, 0, NAME_LEN);
    strncpy(ents[free_slot].name, name, NAME_LEN - 1);
    ents[free_slot].name[NAME_LEN - 1] = '\0';

    uint32_t mod_blocks[4];
    size_t nmod = 0;
    mod_blocks[nmod++] = sb.inode_bitmap;

    uint32_t root_inode_blk = sb.inode_start + ((0 * INODE_SIZE) / BLOCK_SIZE);
    uint32_t new_inode_blk  = sb.inode_start + (((uint32_t)new_inum * INODE_SIZE) / BLOCK_SIZE);
    mod_blocks[nmod++] = root_inode_blk;
    if (new_inode_blk != root_inode_blk) mod_blocks[nmod++] = new_inode_blk;

    mod_blocks[nmod++] = root_dir_blk;

    for (size_t i = 0; i < nmod; i++) {
        for (size_t j = i + 1; j < nmod; j++) {
            if (mod_blocks[j] < mod_blocks[i]) {
                uint32_t t = mod_blocks[i];
                mod_blocks[i] = mod_blocks[j];
                mod_blocks[j] = t;
            }
        }
    }
    uint32_t uniq[4];
    size_t nuniq = 0;
    for (size_t i = 0; i < nmod; i++) {
        if (i == 0 || mod_blocks[i] != mod_blocks[i - 1]) uniq[nuniq++] = mod_blocks[i];
    }

    uint32_t need = (uint32_t)(nuniq * data_record_size() + commit_record_size());
    if (jh.nbytes_used + need > journal_capacity_bytes()) {
        die_msg("Error: journal full. Run: ./journal install");
    }

    for (size_t i = 0; i < nuniq; i++) {
        int idx = cache_find(cache, ncache, uniq[i]);
        if (idx < 0) die_msg("internal: modified block not in cache");
        journal_append_data(fd, &jh, uniq[i], cache[idx].data);
    }
    journal_append_commit(fd, &jh);
    journal_write_header(fd, &jh);

    close(fd);
    printf("OK: logged create('%s') committed (inode=%" PRId32 ").\n", name, new_inum);
}

/* ----------------- install ----------------- */
static void do_install(const char *image_path) {
    int fd = open(image_path, O_RDWR);
    if (fd < 0) die("open");

    struct journal_header jh;
    if (!journal_exists(fd, &jh)) {
        close(fd);
        die_msg("Error: journal does not exist. Nothing to install.");
    }

    uint32_t off = (uint32_t)sizeof(struct journal_header);
    struct pending_data *pending = NULL;
    size_t pending_len = 0, pending_cap = 0;

    while (off + sizeof(struct rec_header) <= jh.nbytes_used) {
        struct rec_header rh;
        pread_all(fd, &rh, sizeof(rh), journal_base_off() + off);

        if (rh.size < sizeof(struct rec_header)) break;
        if (off + rh.size > jh.nbytes_used) break;

        if (rh.type == REC_DATA) {
            uint16_t expected = (uint16_t)(sizeof(struct rec_header) + sizeof(uint32_t) + BLOCK_SIZE);
            if (rh.size != expected) break;

            struct pending_data item;
            pread_all(fd, &item.block_no, sizeof(item.block_no),
                      journal_base_off() + off + sizeof(struct rec_header));
            pread_all(fd, item.data, BLOCK_SIZE,
                      journal_base_off() + off + sizeof(struct rec_header) + sizeof(uint32_t));

            if (pending_len == pending_cap) {
                size_t newcap = pending_cap ? pending_cap * 2 : 8;
                struct pending_data *tmp = realloc(pending, newcap * sizeof(*pending));
                if (!tmp) die("realloc");
                pending = tmp;
                pending_cap = newcap;
            }
            pending[pending_len++] = item;

        } else if (rh.type == REC_COMMIT) {
            if (rh.size != sizeof(struct rec_header)) break;

            for (size_t i = 0; i < pending_len; i++) {
                if (pending[i].block_no < TOTAL_BLOCKS)
                    write_block(fd, pending[i].block_no, pending[i].data);
            }
            pending_len = 0;

        } else {
            break;
        }

        off += rh.size;
    }

    free(pending);

    uint8_t zero[BLOCK_SIZE];
    memset(zero, 0, sizeof(zero));
    for (uint32_t b = 0; b < JOURNAL_BLOCKS; b++) write_block(fd, JOURNAL_BLOCK_IDX + b, zero);

    jh.magic = JOURNAL_MAGIC;
    jh.nbytes_used = (uint32_t)sizeof(struct journal_header);
    journal_write_header(fd, &jh);

    close(fd);
    printf("OK: installed committed transactions and cleared journal.\n");
}

/* ----------------- main ----------------- */
static void usage(const char *prog) {
    fprintf(stderr, "Usage:\n  %s create <name>\n  %s install\n", prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 1; }

    if (strcmp(argv[1], "create") == 0) {
        if (argc != 3) { usage(argv[0]); return 1; }
        do_create(DEFAULT_IMAGE, argv[2]);
        return 0;
    }
    if (strcmp(argv[1], "install") == 0) {
        if (argc != 2) { usage(argv[0]); return 1; }
        do_install(DEFAULT_IMAGE);
        return 0;
    }

    usage(argv[0]);
    return 1;
}
