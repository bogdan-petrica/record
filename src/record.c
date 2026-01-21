/*
 * Copyright (c) 2025 Bogdan Petrica
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/sys/crc.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "record.h"

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////

struct entry_area;

typedef int (*entry_read_t)(struct entry_area* area, size_t entry, void* dst);
typedef size_t (*entry_get_seq_t)(const void* src);
typedef int (*entry_cmp_seq_t)(size_t a, size_t b);

struct entry_area_funcs {
    entry_read_t            read;
    entry_get_seq_t         get_seq;
    entry_cmp_seq_t         cmp_seq;
};

struct entry_area {
    const struct entry_area_funcs*      funcs;

    const struct device*                dev;
    off_t                               off;

    size_t                              page_size;
    size_t                              entry_size;
    size_t                              page_entry_count;       //< entries per page
    size_t                              entry_count;            //< capacity
    size_t                              lost_count;             //< entries lost due to wrap around

    // [head, tail[ define the entry area
    // not_empty distinguishes between empty and full case (head == tail)
    size_t                              head;
    size_t                              tail;
    bool                                not_empty;
};

/*
Simple functions operating on an entry_area, this include:
    - initialization
    - unchecked read
    - checked write
    - checked append with and retry count
    - operations over the field n=area->entry_count for use in higher level functions
*/
static void entry_init(struct entry_area* area,
    const struct entry_area_funcs* funcs,
    struct record_cfg* cfg,
    off_t off,
    size_t size,
    size_t entry_size);
static int entry_append(struct entry_area* area, void* src, void* buf, int retry_count);
static int entry_write(struct entry_area* area, size_t entry, void* src, void* buf);
static int entry_corrupt(struct entry_area* area, size_t entry, uint8_t* buf);
static size_t entry_use_count(struct entry_area* area);
static int entry_read(struct entry_area* area, size_t entry, void* dst);
static off_t entry_addr(struct entry_area* area, size_t entry);
static size_t entry_page(struct entry_area* area, size_t entry);
static size_t entry_inc_next_page(struct entry_area* area, size_t entry);
static size_t entry_inc1(struct entry_area* area, size_t entry);
static size_t entry_inc(struct entry_area* area, size_t entry, size_t count);
static size_t entry_dec1(struct entry_area* area, size_t entry);
static size_t entry_dec(struct entry_area* area, size_t entry, size_t count);
static size_t entry_dist(struct entry_area* area, size_t a, size_t b);

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////
_Static_assert(JOURNAL_ENTRY_SIZE <= RECORD_ENTRY_SIZE);
_Static_assert((DEFAULT_PAGE_SIZE % RECORD_ENTRY_SIZE) == 0);
_Static_assert((DEFAULT_PAGE_SIZE % JOURNAL_ENTRY_SIZE) == 0);

#define RECORD_ENTRY_NO_CRC_SIZE        (RECORD_ENTRY_SIZE - offsetof(struct record_hdr, magic))
#define JOURNAL_ENTRY_NO_CRC_SIZE       (JOURNAL_ENTRY_SIZE - offsetof(struct journal_entry, magic))

#define RECORD_FIND_RESULT_LOW          (1 << 0)
#define RECORD_FIND_RESULT_HIGH         (1 << 1)

#define RECORD_FIND_DISABLE_LOW         (1 << 0)
#define RECORD_FIND_DISABLE_HIGH        (1 << 1)
#define RECORD_FIND_DISABLE_BOTH        (RECORD_FIND_DISABLE_HIGH | RECORD_FIND_DISABLE_LOW)

#define RECORD_FIND_LINEAR_BLOCK_SIZE   32

#define JOURNAL_NOT_EMPTY_FLAG          (1 << 0)

LOG_MODULE_REGISTER(record, LOG_LEVEL_INF);

struct record_data {
    struct entry_area       journal_area;
    struct entry_area       record_area;
    uint16_t                journal_seq;
    uint32_t                record_seq;
    uint32_t                record_write_count;
    struct record_status    status;
    uint8_t                 read_buf[RECORD_ENTRY_SIZE];
};

static struct record_data g_data = {};

/*
Structure used during recovery of an entry area.

The indices j, k, low, and high take values in the range [0, area->entry_count).

The interval [low, high] represents the currently validated region of entries(closed,
at least one entry is valid; passes CRC checks):
    - (low != high) && (low_seq < high_seq)
    - (low == high) && (low_seq == high_seq)

The interval [j, k[ represents the unexplored region. When [j, k[ becomes empty,
the recovery process is complete.

The goal of the algorithm is to expand [low, high] maximally, in an efficient manner,
while preserving sequence ordering.

Initialization is performed with:
    - [low, high] as the initial validated region
    - [j = high + 1, k = low[ as the unexplored region

At each step, the algorithm shrinks [j, k[ by:
    - advancing j (and potentially advancing high or moving low back), or
    - moving k back (and potentially advancing high or moving low back)

At all times, the following invariants hold (with low_seq <= high_seq):
    - high < j <= k <= low
    - k - j < area->entry_count (the full/empty ambiguity is never present)

The algorithm stops with an error if a record m in [j, k[ has a sequence number m_seq
such that any of the following holds:
    - high_seq == m_seq (m > high)
    - low_seq  == m_seq (m < low)
    - high_seq > m_seq > low_seq (ordering constraint violation)

The algorithm may perform binary search within [j, k[. If no valid entry is found,
it falls back to linear search. Each examined entry in [j, k[ is validated against
the rules above; sequence validation is therefore performed on a subset of entries.

During linear search, empty blocks (all 0xFFFF... or all 0x0000...) may be detected.
When this occurs, the [j, k[ region is no longer shrunk on that side. If empty blocks
are found on both sides, the algorithm terminates early.

This empty-block optimization is valid only if no external erase or wipe operations
occur, as multiple empty holes may lead to data loss.

Linear-search pruning is controlled via RECORD_FIND_DISABLE_* flags.
*/
struct record_search {
    struct entry_area* area;

    size_t j;
    size_t k;

    size_t high;
    size_t high_seq;        

    size_t low;
    size_t low_seq;

    int disable;
};

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////

static int record_wipe(struct record_cfg* cfg, off_t off, size_t size, void* buf);
static int record_commit_journal();
static int record_boot(struct record_cfg* cfg, int flags, struct record_status* status);
static bool record_journal_entry_valid(struct entry_area* area, struct journal_entry* journal, size_t* out_count);
static int record_boot_search_window(struct entry_area* area, size_t begin, size_t count, void* dst);
static int record_boot_search(struct entry_area* area, struct record_search* sch, void* dst);
static int record_find_valid_fwd(struct entry_area* area, size_t j, size_t k, void* dst, size_t* out, size_t* out_seq);
static int record_find_valid_bkw(struct entry_area* area, size_t k, size_t j, void* dst, size_t* out, size_t* out_seq);
static int record_find_higher(struct entry_area* area, struct record_search* sc, void* dst);
static int record_find_lower(struct entry_area* area, struct record_search* sc, void* dst);
static int record_find_element(struct entry_area* area, struct record_search* sc, int disable, size_t m, void* dst, int* result);

static int journal_read(struct entry_area* area, size_t entry, void* dst);
static size_t journal_get_seq(const void* src);
static int journal_cmp_seq(size_t a, size_t b);

static int record_entry_read(struct entry_area* area, size_t entry, void* dst);
static size_t record_entry_get_seq(const void* src);
static int record_entry_cmp_seq(size_t a, size_t b);

/*
Special sequence comparison functions for uint16_t and uint32_t.

During recovery, the algorithm needs to determine the relative order of
two sequence numbers, i.e., which entry was written most or least recently.

Sequence numbers can wrap around.

The number of bits used to represent a sequence number imposes a
constraint on the maximum number of consecutive entries that can be stored.

Define:
    dist(a, b) = (b - a) mod 2^n
We say a < b if dist(a, b) < 2^(n-1).

Properties:
    - dist(a, b) + dist(b, a) = 2^n
    - If dist(a, b) < 2^(n-1), then b is more recent.
    - If dist(a, b) >= 2^(n-1), then a is more recent(dist(b, a) < 2^(n-1)).

This implies that the maximum number of consecutive sequence numbers
that can be safely stored is 2^(n-1).

If we allow 2^(n-1) + 1 consecutive elements, ambiguity arises:
    dist(a, a + 2^(n-1)) = 2^(n-1)
    dist(a + 2^(n-1), a) = 2^(n-1)
The algorithm cannot determine which element is most recent.

Example (n=3):
    Max consecutive elements = 2^(3-1) = 4
    Suppose a=7, b=2:
        dist(7, 2) = (2 - 7) mod 8 = 3 < 2^(3-1)
    This indicates that the consecutive elements are: 7, 0, 1, 2

Sequences like a=6, b=2 or a=7, b=3 are invalid if we do not allow
more than 2^(n-1) consecutive sequence numbers, this implies that the
write algorithm does not advance sequence numbers without advancing
tail.
*/
static int cmp_seq16(uint16_t a, uint16_t b);
static int cmp_seq32(uint32_t a, uint32_t b);

static struct entry_area_funcs g_journal_funcs = {
    .read = journal_read,
    .get_seq = journal_get_seq,
    .cmp_seq = journal_cmp_seq,
};

static struct entry_area_funcs g_record_funcs = {
    .read = record_entry_read,
    .get_seq = record_entry_get_seq,
    .cmp_seq = record_entry_cmp_seq,
};

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////

int record_init(struct record_cfg* cfg, int flags)
{
    int rc;

    if (!cfg) {
        return -EINVAL;
    }

    LOG_INF("cfg->off: %08lx, cfg->size: %08x, flags: %04x", cfg->off, cfg->size, flags);

    if (!device_is_ready(cfg->dev)) {
        return -ENODEV;
    }

    // check the following:
    //      - page_size is multiple of DEFAULT_PAGE_SIZE and power of two
    //      - write_size is power of two
    //      - JOURNAL_ENTRY_SIZE and RECORD_ENTRY_SIZE is multiple of write_size
    //      - size and off are multiple of page size
    //
    // this leads to:
    //      - page_size is multiple of write_size
    //      - page_size is multiple of JOURNAL_ENTRY_SIZE
    //      - page_size is multiple of RECORD_ENTRY_SIZE
    //      - page_entry_count is power of two
    if ((cfg->page_size < DEFAULT_PAGE_SIZE) || !IS_POWER_OF_TWO(cfg->page_size)) {
        return -ENOTSUP;
    }

    if (!IS_POWER_OF_TWO(cfg->write_size)) {
        return -ENOTSUP;
    }

    if ((cfg->write_size > JOURNAL_ENTRY_SIZE) || (cfg->write_size > RECORD_ENTRY_SIZE)) {
        return -ENOTSUP;
    }

    __ASSERT_NO_MSG((cfg->page_size & (cfg->write_size - 1)) == 0);
    
    if (cfg->off & (cfg->page_size - 1)) {
        return -EINVAL;
    }

    if (cfg->size & (cfg->page_size - 1)) {
        return -EINVAL;
    }

    struct entry_area* ja = &g_data.journal_area;
    struct entry_area* ra = &g_data.record_area;

    const size_t journal_size = JOURNAL_PAGE_COUNT * cfg->page_size;

    if (cfg->size < journal_size) {
        return -ENOTSUP;
    }

    entry_init(ja, &g_journal_funcs, cfg, 0, journal_size, JOURNAL_ENTRY_SIZE);

    const size_t rem_size = cfg->size - journal_size;

    const size_t record_min_size = RECORD_MIN_PAGE_COUNT * cfg->page_size;

    if (rem_size < record_min_size) {
        return -ENOTSUP;
    }

    const size_t record_size = MIN(rem_size, RECORD_MAX_SIZE);
    entry_init(ra, &g_record_funcs, cfg, journal_size, record_size, RECORD_ENTRY_SIZE);

    rc = record_boot(cfg, flags, &g_data.status);
    if (rc < 0) {
        return rc;
    }
    return 0;
}

int record_shutdown()
{
    int rc = 0;

    LOG_DBG("record shutdown");

    if (g_data.record_write_count) {
        rc = record_commit_journal();
        g_data.record_write_count = 0;
    }

    return rc;
}

/*
Appends the content record src to the record area by calling entry_append().

From time to time a new journal entry is written, overall the
journal hint is considered to be out of sync with the record area,
unless the happy case is encountered(clean shutdown, no corruption).
*/
int record_append(struct record* src)
{
    int rc;

    if (!src) {
        return -EINVAL;
    }

    src->hdr.magic = RECORD_MAGIC;
    src->hdr.seq = g_data.record_seq;
    src->hdr.crc = crc32_ieee((uint8_t*)&src->hdr.magic, RECORD_ENTRY_NO_CRC_SIZE);

    rc = entry_append(&g_data.record_area, (void*)src, g_data.read_buf, g_data.record_area.page_entry_count);
    if (rc < 0) {
        return rc;
    }

    ++g_data.record_seq;
    ++g_data.record_write_count;

    if (g_data.record_write_count >= JOURNAL_COMMIT_PERIOD) {
        rc = record_commit_journal();
        if (rc < 0) {
            return rc;
        }

        g_data.record_write_count = 0;
    }

    return 0;
}

uint32_t record_count()
{
    return entry_use_count(&g_data.record_area);
}

int record_read(size_t offset, struct record* dst)
{
    if (offset >= record_count()) {
        return -EINVAL;
    }

    if (!dst) {
        return -EINVAL;
    }

    int rc;

    struct entry_area* record_area = &g_data.record_area;

    const size_t entry = entry_inc(record_area, record_area->head, offset);
    
    rc = record_entry_read(record_area, entry, dst);
    if (rc < 0) {
        return rc;
    }

    return 0;
}

int record_get_status(struct record_status* status)
{
    if (!status) {
        return -EINVAL;
    }

    *status = g_data.status;

    return 0;
}

int record_corrupt(bool journal_else_record, int flag, size_t off)
{
    int rc;

    struct entry_area* area = journal_else_record ? &g_data.journal_area : &g_data.record_area;
    const size_t count = entry_use_count(area);
    
    if (off >= count) {
        return -EINVAL;
    }

    size_t entry;

    switch (flag) {
    case RECORD_CORRUPT_FLAG_HEAD:
        entry = entry_inc(area, area->head, off);
        break;
    case RECORD_CORRUPT_FLAG_TAIL:
        entry = entry_inc(area, area->head, count - off - 1);
        break;
    default:
        return -EINVAL;
    }

    rc = entry_corrupt(area, entry, g_data.read_buf);
    if (rc < 0) {
        return rc;
    }

    return 0;
}

uint16_t record_journal_count()
{
    return entry_use_count(&g_data.journal_area);
}

uint32_t record_lost_count()
{
    return g_data.record_area.lost_count;
}

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////

static void entry_init(struct entry_area* area,
    const struct entry_area_funcs* funcs,
    struct record_cfg* cfg,
    off_t off,
    size_t size,
    size_t entry_size)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(funcs);
    __ASSERT_NO_MSG(cfg);

    __ASSERT_NO_MSG(cfg->page_size >= DEFAULT_PAGE_SIZE);
    __ASSERT_NO_MSG(IS_POWER_OF_TWO(cfg->page_size));
    __ASSERT_NO_MSG(IS_POWER_OF_TWO(cfg->write_size));

    __ASSERT_NO_MSG(size > 0);
    __ASSERT_NO_MSG(size <= cfg->size);
    __ASSERT_NO_MSG((off <= cfg->size - size));
    __ASSERT_NO_MSG((off & (cfg->page_size - 1)) == 0);
    __ASSERT_NO_MSG((size & (cfg->page_size - 1)) == 0);

    __ASSERT_NO_MSG(entry_size <= RECORD_ENTRY_SIZE);
    __ASSERT_NO_MSG(IS_POWER_OF_TWO(entry_size));
    __ASSERT_NO_MSG((entry_size & (cfg->write_size - 1)) == 0);

    LOG_DBG("area: %p, off: 0x%lx, size: 0x%08x, entry_size: 0x%04x",
        area, off, size, entry_size);

    area->funcs             = funcs;
    area->dev               = cfg->dev;
    area->off               = cfg->off + off;
    area->page_size         = cfg->page_size;
    area->entry_size        = entry_size;
    area->page_entry_count  = cfg->page_size / entry_size;

    area->entry_count       = size / entry_size;
    area->lost_count        = 0;

    area->head              = 0;
    area->tail              = 0;
    area->not_empty         = false;
}

/*
Appends the entry pointed by src to the end of the entry_area, by advancing tail.

The flash memory writes are validated by entry_write(), in case of validation failure
the algorithm goes to next slot up to retry_count.

Each time the algorithm has to write to a new page the page will be erase, old
entries are recycled and head advanced if they are presend on the erased page.

In case of success the area->tail is updated.
*/
static int entry_append(struct entry_area* area, void* src, void* buf, int retry_count)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(src);
    __ASSERT_NO_MSG(buf);
    __ASSERT_NO_MSG(retry_count > 0);

    int rc;

    size_t next = area->tail;
    size_t curr;

    do {
        curr = next;
        next = entry_inc1(area, curr);
        --retry_count;

        const off_t addr = entry_addr(area, curr);
        if ((curr & (area->page_entry_count - 1)) == 0) {
            rc = flash_erase(area->dev, addr, area->page_size);
            if (rc < 0) {
                return rc;
            }

            if (entry_page(area, curr) == entry_page(area, area->head)) {
                if (area->not_empty) {
                    const size_t old_head = area->head;
                    area->head = entry_inc_next_page(area, area->head);
                    area->lost_count += entry_dist(area, old_head, area->head);
                }
            }
        }

        rc = entry_write(area, curr, src, buf);
    } while (retry_count > 0 && (rc < 0));
    
    if (rc >= 0) {
        area->tail = next;
        area->not_empty = true;
    }

    return rc;
}

static int entry_write(struct entry_area* area, size_t entry, void* src, void* buf)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(src);
    __ASSERT_NO_MSG(buf);

    int rc;
    
    const off_t addr = entry_addr(area, entry);
    rc = flash_write(area->dev, addr, src, area->entry_size);
    if (rc < 0) {
        return rc;
    }

    rc = flash_read(area->dev, addr, buf, area->entry_size);
    if (rc < 0) {
        return rc;
    }
    
    if (memcmp(src, buf, area->entry_size)) {
        return -RECORD_ERR_WRITE_CHECK;
    }

    return 0;
}

static int entry_corrupt(struct entry_area* area, size_t entry, uint8_t* buf)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(buf);

    int rc;

    const size_t off = entry_addr(area, entry);

    LOG_DBG("corrupt entry: %d, addr: %08x", entry, off);

    rc = flash_read(area->dev, off, buf, area->entry_size);
    if (rc < 0) {
        return rc;
    }

    int b;
    int e;
    bool found = false;

    for(int j = 0; j < area->entry_size; ++j) {
        if (buf[j]) {
            if (!found) {
                b = j;
            }
            e = j + 1;
            found = true;
        }
    }

    if (!found) {
        return -ENOENT;
    }

    size_t k;
    do {
        k = rand() % (e - b);
    } while (!buf[k]);
    buf[k] = 0;

    rc = flash_write(area->dev, off, buf, area->entry_size);
    if (rc < 0) {
        return rc;
    }

    return 0;
}

static size_t entry_use_count(struct entry_area* area)
{
    __ASSERT_NO_MSG(area);
    const size_t dist = entry_dist(area, area->head, area->tail);
    __ASSERT_NO_MSG(!dist || area->not_empty);
    return (!dist && area->not_empty) ? area->entry_count : dist;
}

static int entry_read(struct entry_area* area, size_t entry, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(dst);
    return flash_read(area->dev, entry_addr(area, entry), dst, area->entry_size);
}

static off_t entry_addr(struct entry_area* area, size_t entry)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    return area->off + entry * area->entry_size;
}

static size_t entry_page(struct entry_area* area, size_t entry)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    return entry / area->page_entry_count;
}

static size_t entry_inc_next_page(struct entry_area* area, size_t entry)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    const size_t page_use_count = entry & (area->page_entry_count - 1);
    const size_t skip = area->page_entry_count - page_use_count;
    return entry_inc(area, entry, skip);
}

static size_t entry_inc1(struct entry_area* area, size_t entry)
{
    return entry_inc(area, entry, 1);
}

static size_t entry_inc(struct entry_area* area, size_t entry, size_t count)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(count <= area->entry_count);
    return (entry + count) % (area->entry_count);
}

static size_t entry_dec1(struct entry_area* area, size_t entry)
{
    return entry_dec(area, entry, 1);
}

static size_t entry_dec(struct entry_area* area, size_t entry, size_t count)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(count <= area->entry_count);
    return entry_inc(area, entry, area->entry_count - count);
}

static size_t entry_dist(struct entry_area* area, size_t a, size_t b)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(a < area->entry_count);
    __ASSERT_NO_MSG(b < area->entry_count);
    return (b + area->entry_count - a) % (area->entry_count);
}

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////

static int record_wipe(struct record_cfg* cfg, off_t off, size_t size, void* buf)
{
    __ASSERT_NO_MSG(cfg);
    __ASSERT_NO_MSG(device_is_ready(cfg->dev));
    __ASSERT_NO_MSG((off & (cfg->write_size - 1)) == 0);
    __ASSERT_NO_MSG((size & (cfg->write_size - 1)) == 0);
    __ASSERT_NO_MSG(buf);

    memset(buf, 0, MIN(size, RECORD_ENTRY_SIZE));

    int rc = 0;
    while ((rc >= 0) && size > 0) {
        const size_t erase_count = MIN(size, RECORD_ENTRY_SIZE);
        rc = flash_write(cfg->dev, off, buf, erase_count);
        size -= erase_count;
        off += erase_count;
    }

    return rc;
}

static int record_commit_journal()
{
    int rc;

    struct entry_area* ra = &g_data.record_area;

    if (!g_data.journal_area.entry_count) {
        return 0;
    }

    LOG_DBG("head: %d, tail: %d, not_empty: %d", ra->head, ra->tail, ra->not_empty);;

    uint16_t flags = 0;

    if (ra->not_empty) {
        flags |= JOURNAL_NOT_EMPTY_FLAG;
    }

    struct journal_entry journal_entry = {
        .magic = JOURNAL_MAGIC,
        .seq   = g_data.journal_seq,
        .flags = flags,
        .head  = ra->head,
        .tail  = ra->tail,
    };

    journal_entry.crc = crc16_ansi((void*)&journal_entry.magic, JOURNAL_ENTRY_NO_CRC_SIZE);

    const int retry_count = g_data.journal_area.page_entry_count;
    rc = entry_append(&g_data.journal_area, (void*)&journal_entry, g_data.read_buf, retry_count);
    if (rc < 0) {
        return rc;
    }

    ++g_data.journal_seq;
    return 0;
}

/*
Initializes record_area and journal_area based on configuration parameters.

First the journal_area is recovered with a full search.

If there is a journal hint that indicates existing entries it uses that
and performs the search with the head and count from it.

If the journal hint can't be used a full search is done on the record_area
with head=0 and count=record_area->entry_count.

After record_area recovery the journal hint is compared to the record_area
found, in case the journal hint indicates data present and no data is present
the boot stops with error, this is to prevent accidental loss of data
in case of heavy corruption.

For a format operation the sequence of first append record entry then
append journal entry as hint is no longer suitable, a new sequence is needed:
- erase journal
- erase record area

This sequence avoids the situation where the journal indicates a non-empty
record area while the record area is actually empty.

A new journal hint is appended if the existing hint is out of sync
with record_area found.
*/
static int record_boot(struct record_cfg* cfg, int flags, struct record_status* status)
{
    __ASSERT_NO_MSG(cfg);
    __ASSERT_NO_MSG(status);

    int rc = 0;

    // check flags
    const bool full_scan    = flags & RECORD_CFG_FLAG_FULL_SCAN;
    const bool wipe         = flags & RECORD_CFG_FLAG_WIPE;
    const bool tail_offset  = flags & RECORD_CFG_FLAG_TAIL_OFFSET;
    const bool next_seq     = flags & RECORD_CFG_FLAG_NEXT_SEQ;
    
    if ((tail_offset || next_seq) && !wipe) {
        return -EINVAL;
    }

    struct journal_entry* last_journal = malloc(sizeof(struct journal_entry));
    struct record* last_record = malloc(sizeof(struct record));

    if (!last_journal || !last_record) {
        rc = -ENOMEM;
        goto out;
    }

    // 0. wipe everything if requested
    if (wipe) {
        LOG_INF("wipe");
        rc = record_wipe(cfg, cfg->off, cfg->size, g_data.read_buf);
        if (rc < 0) {
            goto out;
        }
    }

    struct entry_area* ja = &g_data.journal_area;
    struct entry_area* ra = &g_data.record_area;

    size_t head = 0;
    size_t tail = 0;
    bool not_empty = false;
    size_t count = ra->entry_count;
    bool journal_synced = false;

    // 1. boot journal - full scan
    LOG_INF("journal boot - full scan");
    rc = record_boot_search_window(ja, 0, ja->entry_count, last_journal);
    if (rc >= 0) {
        LOG_INF("last journal, head: %d, tail: %d, not_empty: %d",
            last_journal->head, last_journal->tail, (last_journal->flags & JOURNAL_NOT_EMPTY_FLAG));
        rc = record_journal_entry_valid(ra, last_journal, &count);
        if (rc >= 0) {
            head = last_journal->head;
            tail = last_journal->tail;
            not_empty = last_journal->flags & JOURNAL_NOT_EMPTY_FLAG;
            journal_synced = true;
            LOG_INF("last journal - valid, count: %d", count);
        } else {
            LOG_WRN("last journal - not valid");
        }
    } else {
        if (rc == -RECORD_ERR_SEQ_INVALID) {
            LOG_WRN("journal boot - failed, sequence validation failed");
        }
    }

    // 2. boot record
    if (!count || full_scan) {
        // 2.1. boot record - full scan, forced or journal indicates empty record
        LOG_INF("record boot - full scan");
        rc = record_boot_search_window(ra, 0, ra->entry_count, last_record);
    } else {
        // 2.2. boot record - use journal hint, if present
        LOG_INF("record boot - partial scan, head: %d, count: %d", head, count);
        rc = record_boot_search_window(ra, head, count, last_record);
    }

    if (rc < 0) {
        if (rc == -RECORD_ERR_SEQ_INVALID) {
            LOG_ERR("record boot - failed, sequence validation failed, non recoverable error");
            rc = -RECORD_ERR_RECOVERY;
            goto out;
        } else if (journal_synced && (count > 0)) {
            LOG_ERR("record boot - failed, last journal valid, non recoverable error");
            rc = -RECORD_ERR_RECOVERY;
            goto out;
        } else {
            LOG_INF("record boot - failed, no valid record found, err: %d", rc);
        }
    } else {
        __ASSERT_NO_MSG(record_count() > 0);
        LOG_INF("record boot - done, head: %d, tail: %d, not_empty: %d",
            ra->head, ra->tail, ra->not_empty);
    }

    // record_count() == 0 means failure, not allowed with (journal_sync && count > 0)
    __ASSERT_NO_MSG(!(journal_synced && count > 0) || (record_count() > 0));

    // 3. initialize sequence numbers
    g_data.journal_seq = (record_journal_count() > 0) ? (last_journal->seq + 1) : 0;
    g_data.record_seq = (record_count() > 0) ? (last_record->hdr.seq + 1) : 0;
    g_data.record_write_count = 0;

    // 4. force tail offset and sequence if requested
    if (tail_offset) {
        __ASSERT_NO_MSG(record_count() == 0);
        __ASSERT_NO_MSG(record_journal_count() == 0);
        ra->head = cfg->tail_offset % ra->entry_count;
        ra->tail = cfg->tail_offset % ra->entry_count;
    }

    if (next_seq) {
        __ASSERT_NO_MSG(record_count() == 0);
        __ASSERT_NO_MSG(record_journal_count() == 0);
        __ASSERT_NO_MSG(g_data.record_seq == 0);
        g_data.record_seq = cfg->next_seq;
    }

    LOG_INF("journal next seq: 0x%04x", g_data.journal_seq);
    LOG_INF("record next seq: 0x%08x", g_data.record_seq);

    // 5. commit journal - if needed
    bool match = true;
    // nothing prevents committing journal with (head == tail && !not_empty) which implies count == 0
    if ((journal_synced && count > 0) || (record_count() > 0)) {
        match = match && (ra->head == head);
        match = match && (ra->tail == tail);
        match = match && (ra->not_empty == not_empty);
    }
   
    const bool journal_commit = !match;

    LOG_INF("journal commit: %d", journal_commit);

    if (journal_commit) {
        rc = record_commit_journal();
        if (rc < 0) {
            LOG_WRN("journal commit - failed");
        }
    }

    memset(status, 0, sizeof(*status));

    if (journal_commit) {
        status->flags = RECORD_BOOT_FLAG_DIRTY;
    }

    rc = 0;

out:
    free(last_record);
    free(last_journal);
    return rc;
}

/*
Basic check if journal can be used as hint for the boot procedure recovery
of record area.

This means:
    - head and tail are in range [0, entry_count[
    - not_empty || (head == tail)
    - when count == entry_count both head and tail are page aligned
    - with logical tail < head ( tail wrap around ), (tail - 1) and head can't be on the same page
*/
static bool record_journal_entry_valid(struct entry_area* area, struct journal_entry* journal, size_t* out_count)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(journal);
    __ASSERT_NO_MSG(out_count);

    if (journal->head >= area->entry_count) {
        return -RECORD_ERR_JOURNAL_INVALID;
    }

    if (journal->tail >= area->entry_count) {
        return -RECORD_ERR_JOURNAL_INVALID;
    }

    const size_t dist = entry_dist(area, journal->head, journal->tail);

    const bool not_empty = journal->flags & JOURNAL_NOT_EMPTY_FLAG;

    // assert(!dist || not_empty);
    if (dist && !not_empty) {
        return -RECORD_ERR_JOURNAL_INVALID;
    }

    const size_t count = (!dist && not_empty) ? area->entry_count : dist;

    if (count == area->entry_count) {
        // full condition, head and tail must be page aligned

        if (journal->head & (area->page_entry_count - 1)) {
            return -RECORD_ERR_JOURNAL_INVALID;
        }

        if (journal->tail & (area->page_entry_count - 1)) {
            return -RECORD_ERR_JOURNAL_INVALID;
        }
    } else if (count > area->page_entry_count) {
        // we always have at least two pages, given p_i (offset of page number i)
        //      p_k + page_entry_count + 1 = p_j && k != j

        // if count > page_entry_count => head and last should not be on the same page
        //                             => this indicates no erasure during wraparound
        const size_t head_page = entry_page(area, journal->head);
        const size_t last_page = entry_page(area, entry_dec1(area, journal->tail));

        if (last_page == head_page) {
            return -RECORD_ERR_JOURNAL_INVALID;
        }
    }

    *out_count = count;

    return 0;
}

/*
Performs the initialization of the entry_area by searching the entry area
region [begin, begin + count[.

Count is used to represent interval length as with indices and half open interval is not possible
to distinguish between empty and full entry set. Empty encoding is more important during
recovery(begin == end indicates empty).

It initializes record_search members and calls record_boot_search().

To initialize low and high a forward and backward linear search is performed, skipping over invalid
and empty records.

For reads the dst is used as buffer and on success the memory contains the content of the record with
sequence high_seq.
*/
static int record_boot_search_window(struct entry_area* area, size_t begin, size_t count, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(count > 0);
    __ASSERT_NO_MSG(count <= area->entry_count);
    __ASSERT_NO_MSG(dst);

    LOG_DBG("area: %p, begin: %d, count: %d", area, begin, count);

    int rc;

    size_t low;
    size_t low_seq;

    size_t high;
    size_t high_seq;
    rc = record_find_valid_fwd(area, begin, count, dst, &low, &low_seq);
    if (rc < 0) {
        return rc;
    }

    const size_t end = entry_inc(area, begin, count);
    rc = record_find_valid_bkw(area, end, entry_inc1(area, low), dst, &high, &high_seq);
    if (rc < 0) {
        high = low;
        high_seq = low_seq;
    }

    const int cmp = area->funcs->cmp_seq(low_seq, high_seq);
    if ((cmp == 0) && (low != high)) {
        return -RECORD_ERR_SEQ_INVALID;
    }

    struct record_search sc;

    sc.low         = (cmp < 0) ? low       :   high;
    sc.low_seq     = (cmp < 0) ? low_seq   :   high_seq;

    sc.high        = (cmp < 0) ? high      :   low;
    sc.high_seq    = (cmp < 0) ? high_seq  :   low_seq;

    sc.j           = entry_inc1(area, sc.high);
    sc.k           = sc.low;

    sc.disable     = 0;

    rc = record_boot_search(area, &sc, dst);
    if (rc < 0) {
        return rc;
    }

    return 0;
}

/*
The search algorithm once initialized with [low, high] and [j, k[,
performs binary probes combined with forward and backward linear searches
to shrinks the interval[j, k[ and expands the [low, high] interval until:
    - either [j, k[ is empty
    - or, the search is stopped by finding empty blocks going forward and backward
    - or detects out of sequence condition

At each step the algorithm selects an entry m = j + (k-j) / 2.

If m is valid(CRC check pass) it process it with record_find_element() with shrinks
[j, k[ and expands [low, high] or signals out of sequence.

If m is not valid(CRC check fail) it performs forward linear search
with record_find_higher() and backward linear search with record_find_lower().

The algorithm is guaranteed to find the largest [low, high] valid region
regardless of initial [low, high] under the suppored failure model.

There are conditions that allow the algorithm to converge faster:
    - size of the unexplored region [j, k[ - journal hint helps
    - less fallback to linear search due to invalid records - full storage helps
    - use of empty block detection optimization

The linear searches are done to RECORD_FIND_LINEAR_BLOCK_SIZE to allow next
steps to find a valid m.

At the end the dst is filled with the content of the entry and area members
head, tail and not_empty are set.
*/
static int record_boot_search(struct entry_area* area, struct record_search* sc, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(sc);
    __ASSERT_NO_MSG(dst);

    __ASSERT_NO_MSG(area->funcs->cmp_seq(sc->high_seq, sc->low_seq) >= 0);
    __ASSERT_NO_MSG(entry_dist(area, sc->j, sc->k) < area->entry_count);

    LOG_DBG("sc.low: %d, sc.high: %d, sc.j: %d, sc.k: %d",
        sc->low, sc->high, sc->j, sc->k);

    int rc;

    size_t search_size = entry_dist(area, sc->j, sc->k);

    while (search_size > 0 && sc->disable != RECORD_FIND_DISABLE_BOTH) {
        const size_t m = entry_inc(area, sc->j, entry_dist(area, sc->j, sc->k) / 2);

        rc = area->funcs->read(area, m, dst);
        if (rc >= 0) {
            rc = record_find_element(area, sc, sc->disable, m, dst, NULL);
            if (rc < 0) {
                return rc;
            }
        } else {
            rc = record_find_higher(area, sc, dst);
            if (rc < 0) {
                return rc;
            }

            rc = record_find_lower(area, sc, dst);
            if (rc < 0) {
                return rc;
            }
        }

        const size_t new_search_size = entry_dist(area, sc->j, sc->k);
        __ASSERT_NO_MSG(new_search_size < search_size || sc->disable == RECORD_FIND_DISABLE_BOTH);
        search_size = new_search_size;
    }

    __ASSERT_NO_MSG((sc->high == sc->low) || (area->funcs->cmp_seq(sc->high_seq, sc->low_seq) > 0));

    rc = area->funcs->read(area, sc->high, dst);
    if (rc < 0) {
        return rc;
    }
    
    LOG_DBG("sc.low: %d(sc.low_seq: %u), sc.high: %d(sc.high_seq: %u), sc.j: %d, sc.k: %d",
        sc->low, sc->low_seq, sc->high, sc->high_seq, sc->j, sc->k);

    area->head = sc->low;
    area->tail = entry_inc1(area, sc->high);
    area->not_empty = true;

    LOG_DBG("area.head: %d, area.tail: %d, area.not_empty: %d",
        area->head, area->tail, area->not_empty);

    return 0;
}

/*
Performs forward linear search in the interval [j, j+count[
and stops when on the first valid entry encountered, *out,
with sequence number *out_seq.

The preconditions are:
    - j < area->entry_count
    - count <= area->entry_count
*/
static int record_find_valid_fwd(struct entry_area* area, size_t j, size_t count, void* dst, size_t* out, size_t* out_seq)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(j < area->entry_count);
    __ASSERT_NO_MSG(count <= area->entry_count);
    __ASSERT_NO_MSG(dst);
    __ASSERT_NO_MSG(out);
    __ASSERT_NO_MSG(out_seq);

    LOG_DBG("j: %d, count: %d", j, count);

    int rc = -ENOENT;

    while(count > 0 && (rc < 0)) {
        rc  = area->funcs->read(area, j, dst);
        if (rc >= 0) {
            *out = j;
            *out_seq = area->funcs->get_seq(dst);
        }
        j = entry_inc1(area, j);
        --count;
    }

    LOG_DBG("rc: %d, *out: %d", rc, *out);

    return rc;
}

/*
Performs backward linear search in the interval [j, [k
and stops when on the first valid entry encountered,
*out, with sequence number *out_seq.

Note the reversal of the function (k and j instead of j and
k).
*/
static int record_find_valid_bkw(struct entry_area* area, size_t k, size_t j, void* dst, size_t* out, size_t* out_seq)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry_dist(area, k, j) > 0);
    __ASSERT_NO_MSG(entry_dist(area, k, j) < area->entry_count);
    __ASSERT_NO_MSG(dst);
    __ASSERT_NO_MSG(out);
    __ASSERT_NO_MSG(out_seq);

    LOG_DBG("k: %d, j: %d", k, j);

    int rc = -ENOENT;

    while((k != j) && (rc < 0)) {
        k = entry_dec1(area, k);
        rc  = area->funcs->read(area, k, dst);
        if (rc >= 0) {
            *out = k;
            *out_seq = area->funcs->get_seq(dst);
        }
    }

    LOG_DBG("rc: %d, *out: %d", rc, *out);

    return rc;
}

/*
Performs a forward linear search with the aim of shrinking [j, k[
and expand [low, high] by calling record_find_element() with valid
records.

Stops on any of the following:
    - [j, k[ is empty
    - forward linear search is disabled by finding empty blocks
    - up to RECORD_FIND_LINEAR_BLOCK_SIZE elements(valid or not)
      were processed
    - out of sequence condition detected
*/
static int record_find_higher(struct entry_area* area, struct record_search* sc, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(sc);
    __ASSERT_NO_MSG(dst);

    __ASSERT_NO_MSG(area->funcs->cmp_seq(sc->high_seq, sc->low_seq) >= 0);
    __ASSERT_NO_MSG(entry_dist(area, sc->j, sc->k) < area->entry_count);

    LOG_DBG("sc.low: %d, sc.high: %d, sc.j: %d, sc.k: %d",
        sc->low, sc->high, sc->j, sc->k);

    int rc;
    int result = 0;

    size_t search_size = entry_dist(area, sc->j, sc->k);

    size_t rem = RECORD_FIND_LINEAR_BLOCK_SIZE;
    
    while ((sc->j != sc->k) && !(sc->disable & RECORD_FIND_DISABLE_HIGH) && (rem > 0)) {
        rc = area->funcs->read(area, sc->j, dst);
        --rem;
        if (rc < 0) {
            if (rc == -RECORD_ERR_READ_EMPTY) {
                sc->disable |= RECORD_FIND_DISABLE_HIGH;
            }
            sc->j = entry_inc1(area, sc->j);
            continue;
        }
        
        rc = record_find_element(area, sc, sc->disable, sc->j, dst, &result);
        if (rc < 0) {
            return rc;
        }

        const size_t new_search_size = entry_dist(area, sc->j, sc->k);
        __ASSERT_NO_MSG(new_search_size < search_size);
        search_size = new_search_size;

        if (result == RECORD_FIND_RESULT_LOW) {
            __ASSERT_NO_MSG(search_size == 0);
        }
    }
    
    LOG_DBG("sc.low: %d, sc.high: %d, sc.j: %d, sc.k: %d",
        sc->low, sc->high, sc->j, sc->k);

    return 0;
}

/*
Same as record_find_higher() but it does a linear backward search in the interval
[j, [k( goes k-1, k-2 .... j ).
*/
static int record_find_lower(struct entry_area* area, struct record_search* sc, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(sc);
    __ASSERT_NO_MSG(dst);

    __ASSERT_NO_MSG(area->funcs->cmp_seq(sc->high_seq, sc->low_seq) >= 0);
    __ASSERT_NO_MSG(entry_dist(area, sc->j, sc->k) < area->entry_count);

    LOG_DBG("sc.low: %d, sc.high: %d, sc.j: %d, sc.k: %d",
        sc->low, sc->high, sc->j, sc->k);
    
    int rc;
    int result = 0;

    size_t search_size = entry_dist(area, sc->j, sc->k);

    size_t rem = RECORD_FIND_LINEAR_BLOCK_SIZE;
    
    while ((sc->k != sc->j) && !(sc->disable & RECORD_FIND_DISABLE_LOW) && (rem > 0)) {
        const size_t i = entry_dec1(area, sc->k);
        rc = area->funcs->read(area, i, dst);
        --rem;
        if (rc < 0) {
            if (rc == -RECORD_ERR_READ_EMPTY) {
                sc->disable |= RECORD_FIND_DISABLE_LOW;
            }
            sc->k = i;
            continue;
        }

        rc = record_find_element(area, sc, sc->disable, i, dst, &result);
        if (rc < 0) {
            return rc;
        }

        const size_t new_search_size = entry_dist(area, sc->j, sc->k);
        __ASSERT_NO_MSG(new_search_size < search_size);
        search_size = new_search_size;

        if (result == RECORD_FIND_RESULT_HIGH) {
            __ASSERT_NO_MSG(search_size == 0);
        }
    }
    
    LOG_DBG("sc.low: %d, sc.high: %d, sc.j: %d, sc.k: %d",
        sc->low, sc->high, sc->j, sc->k);

    return 0;
}

/*
Given a new entry with index m, with j <= m < k the function:
    - shrinks [j, k[ and expands [low, high] based on the sequence of m
    - or, returns failure due to out of sequence condition

The function also gets a disable flag(RECORD_FIND_DISABLE_*), this
flag communicates if a block empty optimization was applied while
searching forward or backward.

This means:
    - searching forward and finding empty blocks
        - m_seq > high_seq not expected
        - out of sequence condition
    - searching backward and finding empty blocks
        - m_seq < low_seq not expected
        - out of sequence condition
*/
static int record_find_element(struct entry_area* area, struct record_search* sc, int disable, size_t m, void* dst, int* result)
{
    __ASSERT_NO_MSG(area->funcs->cmp_seq(sc->high_seq, sc->low_seq) >= 0);
    __ASSERT_NO_MSG(entry_dist(area, sc->j, m) < entry_dist(area, sc->j, sc->k));
    __ASSERT_NO_MSG(!(disable & RECORD_FIND_DISABLE_HIGH) || !(disable & RECORD_FIND_DISABLE_LOW));

    const size_t m_seq = area->funcs->get_seq(dst);
    int cmp;
    cmp = area->funcs->cmp_seq(m_seq, sc->low_seq);

    if (!cmp) {
        return -RECORD_ERR_SEQ_INVALID;
    }

    if (cmp < 0) {
        if (disable & RECORD_FIND_DISABLE_LOW) {
            return -RECORD_ERR_SEQ_INVALID;
        }

        sc->low = m;
        sc->low_seq = m_seq;
        // the interval is decreasing
        sc->k = sc->low;

        if (result) {
            *result = RECORD_FIND_RESULT_LOW;
        }

        return 0;
    }

    cmp = area->funcs->cmp_seq(sc->high_seq, m_seq);

    if (!cmp) {
        return -RECORD_ERR_SEQ_INVALID;
    }

    if (cmp < 0) {
        if (disable & RECORD_FIND_DISABLE_HIGH) {
            return -RECORD_ERR_SEQ_INVALID;
        }

        sc->high = m;
        sc->high_seq = m_seq;
        sc->j = entry_inc1(area, sc->high);

        if (result) {
            *result = RECORD_FIND_RESULT_HIGH;
        }

        return 0;
    }

    // seq[j] > seq[m] > seq[k] with j < m < k
    // non increasing sequence
    return -RECORD_ERR_SEQ_INVALID;
}

static int journal_read(struct entry_area* area, size_t entry, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(dst);

    int rc;

    struct journal_entry* journal_entry = dst;

    rc = entry_read(area, entry, dst);
    if (rc < 0) {
        return rc;
    }

    if (journal_entry->magic != JOURNAL_MAGIC) {
        return -RECORD_ERR_READ_CHECK;
    }

    const uint16_t crc = crc16_ansi((void*)&journal_entry->magic, JOURNAL_ENTRY_NO_CRC_SIZE);
    if (crc != journal_entry->crc) {
        return -RECORD_ERR_READ_CHECK;
    }

    return 0;
}

static size_t journal_get_seq(const void* src)
{
    __ASSERT_NO_MSG(src);
    return ((const struct journal_entry*)src)->seq;
}

static int journal_cmp_seq(size_t a, size_t b)
{
    return cmp_seq16(a, b);
}

static int record_entry_read(struct entry_area* area, size_t entry, void* dst)
{
    __ASSERT_NO_MSG(area);
    __ASSERT_NO_MSG(entry < area->entry_count);
    __ASSERT_NO_MSG(dst);

    int rc;

    struct record* record = dst;
    
    rc = entry_read(area, entry, dst);
    if (rc < 0) {
        return rc;
    }

    if (record->hdr.magic != RECORD_MAGIC) {
        return -RECORD_ERR_READ_CHECK;
    }

    const uint32_t crc = crc32_ieee((uint8_t*)&record->hdr.magic, RECORD_ENTRY_NO_CRC_SIZE);
    if (crc != record->hdr.crc) {
        return -RECORD_ERR_READ_CHECK;
    }

    return 0;
}

static size_t record_entry_get_seq(const void* src)
{
    __ASSERT_NO_MSG(src);
    return ((struct record*)src)->hdr.seq;
}

static int record_entry_cmp_seq(size_t a, size_t b)
{
    return cmp_seq32(a, b);
}

static int cmp_seq16(uint16_t a, uint16_t b)
{
    const uint16_t d = b - a;
    const uint16_t limit = UINT16_MAX / 2 + 1;
    return d < limit ? (d ? -1 : 0) : 1;
}

static int cmp_seq32(uint32_t a, uint32_t b)
{
    const uint32_t d = b - a;
    const uint32_t limit = UINT32_MAX / 2 + 1;
    return d < limit ? (d ? -1 : 0) : 1;
}

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////
