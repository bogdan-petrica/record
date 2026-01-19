/*
 * Copyright (c) 2025 Bogdan Petrica
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/util.h>

#include "record.h"

#define PAGE_SIZE               4096

struct seq_arr {
    size_t* data;
    size_t cap;
    size_t count;
};

static void seq_arr_init(struct seq_arr* arr)
{
    arr->data = 0;
    arr->cap = 0;
    arr->count = 0;
}

static void seq_arr_free(struct seq_arr* arr)
{
    free(arr->data);
    arr->data = 0;
    arr->cap = 0;
    arr->count = 0;
}

static int seq_arr_insert(struct seq_arr* arr, size_t seq, size_t pos)
{
    if (pos > arr->count) {
        return -EINVAL;
    }

    if (arr->count == arr->cap) {
        const size_t new_cap = (arr->cap < 4) ? 4 : (1 << (LOG2(arr->cap) + 1));
        size_t* new_data = realloc(arr->data, sizeof(size_t) * new_cap);
        if (!new_data) {
            return -ENOMEM;
        }
        arr->data = new_data;
        arr->cap = new_cap;
    }

    for(size_t j = arr->count; j > pos; --j) {
        arr->data[j] = arr->data[j - 1];
    }

    arr->data[pos] = seq;
    ++arr->count;
    return 0;
}

static size_t seq_arr_get(struct seq_arr* arr, size_t j)
{
    return arr->data[j];
}

static size_t seq_arr_find_lower(struct seq_arr* arr, size_t seq, size_t begin, size_t end)
{
    begin = MIN(begin, arr->count);
    end = MIN(end, arr->count);
    begin = MIN(begin, end);

    size_t j = begin;
    while ((j < end) && (arr->data[j] < seq)) {
        ++j;
    }

    //!(j < end) || (seq <= arr->data[j])

    return j;
}

static void seq_arr_erase(struct seq_arr* arr, size_t begin, size_t end)
{
    begin = MIN(begin, arr->count);
    end = MIN(end, arr->count);
    begin = MIN(begin, end);

    for(size_t k = 0; k < arr->count - end; ++k) {
        arr->data[begin + k] = arr->data[end + k];
    }

    arr->count -= end - begin;
}

struct basic_test_fixture {
    struct record_cfg base_cfg;
    struct record_cfg cfg;
    off_t next_off;
    struct record record;
    size_t first_seq;
    size_t next_seq;

    struct seq_arr non_seq;
    
    char buf[32];
};


struct seq_iter {
    struct basic_test_fixture* fixture;
    size_t seq;
    size_t pos;
};

static void seq_iter_advance(struct seq_iter* iter)
{
    struct seq_arr* non_seq = &iter->fixture->non_seq;
    const size_t next_seq = iter->fixture->next_seq;

    while ((iter->seq < next_seq)) {
        iter->pos = seq_arr_find_lower(non_seq, iter->seq, iter->pos, non_seq->count);

        if (iter->pos == non_seq->count) {
            break;
        }

        //assert(iter->pos < non_seq->count);
        if (iter->seq < seq_arr_get(non_seq, iter->pos)) {
            break;
        }

        ++iter->seq;
    }
}

static void seq_iter_init(struct seq_iter* iter, struct basic_test_fixture* fixture)
{
    iter->fixture = fixture;
    iter->seq = fixture->first_seq;
    iter->pos = 0;
    seq_iter_advance(iter);
}

static void seq_iter_next(struct seq_iter* iter)
{
    ++iter->seq;
    seq_iter_advance(iter);
}

static int seq_iter_valid(struct seq_iter* iter)
{
    return iter->seq < iter->fixture->next_seq;
}

static int test_record_cfg(struct record_cfg* cfg)
{
	int rc;
	cfg->dev = DEVICE_DT_GET(DT_NODELABEL(mx25r64));
	if ( !device_is_ready(cfg->dev) ) {
		return -ENODEV;
	}

	uint64_t size;
    rc = flash_get_size(cfg->dev, &size);
	if (rc < 0) {
		return rc;
	}

	const size_t page_count = flash_get_page_count(cfg->dev);
    const size_t page_size = size / page_count;
    const size_t write_size = flash_get_write_block_size(cfg->dev);

    cfg->off = 0;
	cfg->size = size > SIZE_MAX ? (SIZE_MAX & ~(page_size - 1)) : size;
    cfg->page_size = page_size;
    cfg->write_size = write_size;

    printk("Flash info\r\n");
    printk("    Size        : % 8d bytes\r\n", cfg->size);
    printk("    Page count	: % 8d bytes\r\n", page_count);
    printk("    Page size   : % 8d bytes\r\n", cfg->page_size);
    printk("    Write size  : % 8d bytes\r\n", cfg->write_size);

	return 0;
}

static void* basic_test_setup()
{
    struct basic_test_fixture* fixture = malloc(sizeof(struct basic_test_fixture));
    zassume_true(fixture);
    zassume_true(!test_record_cfg(&fixture->base_cfg));
    zassume_true(fixture->base_cfg.size >= 8 * 1024 * 1024);
    zassume_true(fixture->base_cfg.page_size >= PAGE_SIZE);
    zassume_true((fixture->base_cfg.page_size & (PAGE_SIZE - 1)) == 0);

    srand(k_uptime_get() % RAND_MAX);

    const off_t page_off = rand() % (fixture->base_cfg.size / PAGE_SIZE);
    fixture->next_off = page_off * PAGE_SIZE;

    seq_arr_init(&fixture->non_seq);

    return fixture;
}

static void basic_test_before(void* f)
{
    struct basic_test_fixture* fixture = f;
    fixture->first_seq = 0;
    fixture->next_seq = 0;

    seq_arr_erase(&fixture->non_seq, 0, fixture->non_seq.count);
}

static void basic_test_teardown(void* f)
{
    struct basic_test_fixture* fixture = f;
    seq_arr_free(&fixture->non_seq);
}

static void basic_test_init(struct basic_test_fixture* fixture, size_t size)
{
    zassume_equal(JOURNAL_COMMIT_PERIOD, 16);

    zassume_true((size & (PAGE_SIZE - 1)) == 0);
    zassume_true(size / PAGE_SIZE > JOURNAL_PAGE_COUNT);
    zassume_true(size <= fixture->base_cfg.size);

    struct record_cfg* cfg = &fixture->cfg;

    *cfg = fixture->base_cfg;

    if (fixture->next_off + size > fixture->base_cfg.size) {
        fixture->next_off = 0;
    }

    cfg->off = fixture->next_off;
    cfg->size = size;

    fixture->next_off += size;

    printf("basic_test_init, off: %08lx, size: %08x\r\n", cfg->off, cfg->size);
}

static int basic_test_read_first_seq(struct basic_test_fixture* fixture, size_t* out_seq)
{
    int rc;
    const size_t count = record_count();
    size_t j;

    j = 0;
    rc = -ENOENT;
    while ((j < count) && (rc < 0)) {
        rc = record_read(j, &fixture->record);
        if (rc >= 0) {
            sscanf((char*)&fixture->record.raw, "entry %d", out_seq);
        } else {
            ++j;
        }
    }

    return rc;
}

static void basic_test_append_entries(struct basic_test_fixture* fixture, size_t count)
{
    const struct record_cfg* cfg = &fixture->cfg;
    const size_t cap = (cfg->size - cfg->page_size * JOURNAL_PAGE_COUNT) / RECORD_ENTRY_SIZE;
    const size_t block_cap = cfg->page_size / RECORD_ENTRY_SIZE;

    printf("basic_test_append_entries, count: %d\r\n", count);
    for(size_t j = 0; j < count; ++j) {
        sprintf(fixture->buf, "entry %d", fixture->next_seq);
        memset(&fixture->record, 0, sizeof(fixture->record));
        strcpy(&fixture->record.raw[0], fixture->buf);

        const uint32_t old_count = record_count();
        const uint32_t old_lost = record_lost_count();
        zassert_true(!record_append(&fixture->record));

        ++fixture->next_seq;

        if (record_lost_count() > old_lost) {
            const size_t lost = record_lost_count() - old_lost;

            // record_count() and record_lost_count() must be consistent
            zassert_true(lost <= old_count);
            zassert_true(record_count() >= old_count - lost + 1);

            // erase only when remaining available space was under one
            // page_entry_count
            zassert_true(old_count >= cap - block_cap + 1);

            printf("old count: %d, count: %d, lost: %d\r\n", old_count, record_count(), lost);

            size_t first_seq;
            zassert_true(!basic_test_read_first_seq(fixture, &first_seq));
            printf("old first seq: %d, first seq: %d\r\n", fixture->first_seq, first_seq);
            zassert_true(fixture->first_seq < first_seq);

            struct seq_iter k;
            seq_iter_init(&k, fixture);
            size_t prev_first_valid_seq;

            // acceptable seq:
            //      lower bound > old first_seq
            //      upper bound <= first valid sequence after skipping lost
            //                     from the previous first valid
            if (seq_iter_valid(&k)) {
                prev_first_valid_seq = k.seq;

                zassert_true(prev_first_valid_seq < first_seq);

                while (seq_iter_valid(&k) && (k.seq - prev_first_valid_seq < lost)) {
                   seq_iter_next(&k);
                }
            }

            if (seq_iter_valid(&k)) {
                zassert_true(first_seq <= k.seq);
            } else {
                zassert_true(first_seq <= fixture->next_seq - 1);
            }

            const size_t pos = seq_arr_find_lower(&fixture->non_seq, first_seq, 0, fixture->non_seq.count);
            if (pos < fixture->non_seq.count) {
                zassert_true(first_seq < seq_arr_get(&fixture->non_seq, pos));
            }

            seq_arr_erase(&fixture->non_seq, 0, pos);

            fixture->first_seq = first_seq;
        }
    }
}

static void basic_test_check_entries(struct basic_test_fixture* fixture)
{
    const size_t count = record_count();

    printf("basic_test_check_entries, record_count: %d\r\n", count);

    int rc;

    struct seq_iter j;
    seq_iter_init(&j, fixture);

    size_t k = 0;

    while (seq_iter_valid(&j) && (k < count)) {
        rc = record_read(k, &fixture->record);

        if (rc < 0) {
            zassert_true(rc == -RECORD_ERR_READ_CHECK);
        } else {
            size_t actual_seq;
            sscanf((char*)&fixture->record.raw, "entry %d", &actual_seq);
            zassert_equal(j.seq, actual_seq);
            seq_iter_next(&j);
        }
        ++k;
    }

    zassert_true(!seq_iter_valid(&j));
    zassert_equal(k, count);
}

static int basic_test_corrupt_entry(struct basic_test_fixture* fixture)
{
    int rc;

    zassert_true(record_count() > 0);

    const size_t j = rand() % record_count();
    rc = record_read(j, &fixture->record);
    if (rc < 0) {
        return rc;
    }

    size_t seq;
    sscanf((char*)fixture->record.raw, "entry %d", &seq);

    printf("corrupt entry: %d, seq: %d\r\n", j, seq);

    const size_t pos = seq_arr_find_lower(&fixture->non_seq, seq, 0, fixture->non_seq.count);
    if (pos < fixture->non_seq.count) {
        zassert_true(seq < seq_arr_get(&fixture->non_seq, pos));
    }

    zassert_true(fixture->first_seq <= seq);
    zassert_true(seq < fixture->next_seq);

    zassert_true(!record_corrupt(false, RECORD_CORRUPT_FLAG_HEAD, j));
    zassert_true(!seq_arr_insert(&fixture->non_seq, seq, pos));

    return 0;
}

/*
Test:
    - generic test to check survival of entries after power cut

Steps:
    1. initialize
    2. append write_count entries
    3. read check_count entries
    4. EXPECT that all entries are valid
    5. simulate power cut
    6. initialize
    7. read check_count entries
    8. EXPECT that all entries are valid
*/
static void basic_test_power_cut(struct basic_test_fixture* fixture, size_t write_count, size_t check_count, bool dirty)
{
    printf("basic_test_power_cut, write_count: %d, check_count: %d\r\n", write_count, check_count);

    struct record_status status;

    zassert_true(!record_init(&fixture->cfg, 0));

    basic_test_append_entries(fixture, write_count);
    zassert_equal(record_count(), check_count);
    basic_test_check_entries(fixture);

    // boot after power cut
    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_true(!record_get_status(&status));
    zassert_true(dirty == (status.flags & RECORD_BOOT_FLAG_DIRTY));
    zassert_equal(record_count(), check_count);
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());

    // clean boot
    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_true(!record_get_status(&status));
    zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    zassert_equal(record_count(), check_count);
    zassert_true(!record_shutdown());
}

/*
Test:
    - generic test that forces full record scan

Setup:
    1. initialize(wipe & set tail_offset=offset & set next_seq=seq)
    2. append write_count entries
    3. read write_count entries
    4. EXPECT entries are valid
    5. shutdown

Steps:
    1. initialize(full scan)
    2. read write_count entries
    3. EXPECT entries are valid
    4. shutdown
*/
static void basic_test_full_scan(struct basic_test_fixture* fixture, size_t offset, uint32_t seq, size_t write_count)
{
    struct record_status status;

    fixture->cfg.tail_offset = offset;
    fixture->cfg.next_seq = seq;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE | RECORD_CFG_FLAG_TAIL_OFFSET | RECORD_CFG_FLAG_NEXT_SEQ));
    zassert_true(!record_get_status(&status));
    zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    basic_test_append_entries(fixture, write_count);
    zassert_equal(record_count(), write_count);
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());

    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_FULL_SCAN));
    zassert_true(!record_get_status(&status));
    zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    zassert_equal(record_count(), write_count);
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());
}

/*
Test:
    - generic test to corrupt journal
    - adds write_count entries and checks for check_count entries

Steps:
    1. initialize(no wipe) and append write_count entries
    2. expect check_count entries available and valid
    3. shutdown
    4. with x=0.5 probability corrupt journal tail with offset = 0
    5. else corrupt around tail with random offset, this is in range [0, record_journal_count()[
    6. initialize
    7. expect check_count entries available and valid
    8. shutdown
*/
static void basic_test_corrupt_journal(struct basic_test_fixture* fixture, size_t write_count, size_t check_count)
{
    int rc;

    zassert_true(!record_init(&fixture->cfg, 0));
    basic_test_append_entries(fixture, write_count);
    zassert_equal(record_count(), check_count);
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());

    if (rand() < RAND_MAX/2 + 1) {
        printf("corrupt journal tail, off: 0\r\n");
        rc = record_corrupt(true, RECORD_CORRUPT_FLAG_TAIL, 0);
        zassert_true((rc >= 0));
    } else {
        const size_t off = rand() % record_journal_count();
        printf("corrupt journal tail, off: %d\r\n", off);
        rc = record_corrupt(true, RECORD_CORRUPT_FLAG_TAIL, off);
        zassert_true((rc >= 0) || (rc == -RECORD_ERR_READ_CHECK));
    }

    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_equal(record_count(), check_count);
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());
}

ZTEST_SUITE(basic_test, NULL, basic_test_setup, basic_test_before, NULL, basic_test_teardown);

/*
Test:
    - fresh initial boot
    - test clean shutdown no data

Steps:
    1. initialize(wipe)
    2. EXPECT no entries
    3. shutdown
    4. initialize again
    5. EXPECT no entries
    6. shutdown
*/
ZTEST_F(basic_test, clean_init)
{
    //ztest_test_skip();

    basic_test_init(fixture, 4 * PAGE_SIZE);

    printf("Test clean_init\r\n");

    struct record_status status;

    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_get_status(&status));
    zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    zassert_equal(record_count(), 0);
    zassert_true(!record_shutdown());

    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_true(!record_get_status(&status));
    zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    zassert_equal(record_count(), 0);
    zassert_true(!record_shutdown());
}

/*
Test:
    - initialization with size < 2 * PAGE_SIZE(record_area) + 2 * PAGE_SIZE(journal_area)

Steps:
    1. call record_init() with cfg->size == 3 * cfg->page_size
    2. EXPECT rc == -ENOTSUP
    3. call record_init() with cfg->size == 4 * cfg->page_size
    4. EXPECT rc == 0
    5. shutdown
*/
ZTEST_F(basic_test, init_small_size)
{
    //ztest_test_skip();

    int rc;

    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->cfg.size = fixture->cfg.page_size * 3;
    rc = record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE);
    zassert_equal(rc, -ENOTSUP);

    fixture->cfg.size = fixture->cfg.page_size * 4;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());
}

/*
Test:
    - initialization with cfg->off not multiple of size->page_size
    - initialization with cfg->size not multiple of size->page_size

Steps:
    1. call record_init() with cfg->off not multiple of cfg->page_size
    2. EXPECT rc == -EINVAL
    3. call record_init() with cfg->size not multiple of cfg->page_size
    4. EXPECT rc == -EINVAL
    5. call record_init() with proper cfg->off and cfg->size
    6. EXPECT rc == 0
    7. shutdown
*/
ZTEST_F(basic_test, init_invalid_off_size)
{
    //ztest_test_skip();

    int rc;

    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->cfg.size += 1;
    rc = record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE);
    zassert_equal(rc, -EINVAL);

    fixture->cfg.size -= 1;
    fixture->cfg.off += 1;
    rc = record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE);
    zassert_equal(rc, -EINVAL);

    fixture->cfg.off -= 1;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());
}

/*
Test:
    - initialization with cfg->page_size not multiple of 4096

Steps:
    1. call record_init() with cfg->page_size == 4097
    2. expect rc == -ENOTSUP
    3. call record_init() with cfg->page_size == 4066
    4. expect rc == 0
    5. shutdown
*/
ZTEST_F(basic_test, init_invalid_page_size)
{
    //ztest_test_skip();

    int rc;

    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->cfg.page_size += 1;
    rc = record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE);
    zassert_equal(rc, -ENOTSUP);

    fixture->cfg.page_size -= 1;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());
}

/*
Test:
    - basic test with cfg->page_size == 8192

Setup:
    - use 6 pages for record area entries(32 * 6 = 192 entries)
    - initialize with cfg->page_size = 8192
    - initialize(wipe)

Steps:
    1. append 85 entries
    2. append 63 entries
    3. EXPECT 148 entries available and valid
    4. append 45 entries
    5. EXPECT 161 entries available and valid(32 lost)
    6. shutdown
    7. initialize
    8. EXPECT 161 entries available and valid
    9. shutdown
*/
ZTEST_F(basic_test, init_large_page_size)
{
    //ztest_test_skip();

    const size_t page_size = 2 * fixture->base_cfg.page_size;
    const size_t size = 8 * page_size;
    zassert_true(size <= fixture->base_cfg.size);

    const off_t page_off = rand() % ((fixture->base_cfg.size - size) / page_size);

    fixture->cfg = fixture->base_cfg;
    fixture->cfg.page_size = page_size;
    fixture->cfg.off = page_off * page_size;
    fixture->cfg.size = size;

    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    
    basic_test_append_entries(fixture, 85);
    basic_test_append_entries(fixture, 63);

    zassert_equal(record_count(), 148);
    basic_test_check_entries(fixture);

    basic_test_append_entries(fixture, 45);

    zassert_equal(record_count(), 161);
    basic_test_check_entries(fixture);

    zassert_true(!record_shutdown());

    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_equal(record_count(), 161);
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());
}

/*
Test:
    - initialization with cfg->write_size not multiple of two
    - initialization with cfg->write_size higher than JOURANL_ENTRY_SIZE

Steps:
    1. call record_init() with cfg->write_size not multiple of two
    2. EXPECT rc == -ENOTSUP
    3. call record_init() with cfg->write_size > JOURNAL_ENTRY_SIZE
    4. EXPECT rc == -ENOTSUP
    5. call record_init() with cfg->write_size == 4
    6. EXPECT rc == 0
    7. shutdown
*/
ZTEST_F(basic_test, init_invalid_write_size)
{
    //ztest_test_skip();

    int rc;
    
    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->cfg.write_size += 6;
    rc = record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE);
    zassert_equal(rc, -ENOTSUP);

    fixture->cfg.write_size = JOURNAL_ENTRY_SIZE + 1;
    rc = record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE);
    zassert_equal(rc, -ENOTSUP);

    fixture->cfg.write_size = JOURNAL_ENTRY_SIZE;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());
}

/*
Test:
    - test data persistence across multiple clean restarts
    - test max capacity scenario
    - test initialize data based on journal entries, including journal entries written at shutdown

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)
    - initialize(wipe)

Steps:
    1. append up to 20 entries in a batch
    2. read all written entries( up to maximum capacity )
    3. EXPECT all available entries are valid
    4. shutdown
    5. initialize
    5. repeat steps starting from 1 several times
*/
ZTEST_F(basic_test, clean_shutdown_data)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);

    const size_t test_rounds = 16;
    const size_t test_writes = 20;

    struct record_status status;

    printf("Test clean_shutdown_data\r\n");

    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_get_status(&status));
    zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    zassert_equal(record_count(), 0);

    for (size_t k = 0; k < test_rounds; ++k) {
        printf("Test round %d\r\n", k);

        basic_test_append_entries(fixture, test_writes);

        basic_test_check_entries(fixture);

        zassert_true(!record_shutdown());
        zassert_true(!record_init(&fixture->cfg, 0));
        zassert_true(!record_get_status(&status));
        zassert_true(!(status.flags & RECORD_BOOT_FLAG_DIRTY));
    }

    zassert_true(!record_shutdown());
}


/*
Test:
    - invalid usage of record_read() when passed logical record ids higher than record_count()

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)
    - initialize(wipe, tail_offset = 80)

Steps:
    1. append 80 entries
    2. append 17 entries(actual 81)
    3. append 13 entries
    4. EXPECT 94 entries available and valid
    5. EXPECT record 93 available
    6. EXPECT entries 93, 95 and 2005 not available
    7. EXPECT rc == -EINVAL
    8. shutdown
*/
ZTEST_F(basic_test, record_read_invalid)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->cfg.tail_offset = 80;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE | RECORD_CFG_FLAG_TAIL_OFFSET));

    basic_test_append_entries(fixture, 80);
    basic_test_append_entries(fixture, 17);
    basic_test_append_entries(fixture, 13);

    zassert_equal(record_count(), 94);
    basic_test_check_entries(fixture);

    zassert_true(!record_read(93, &fixture->record));
    zassert_equal(record_read(94, &fixture->record), -EINVAL);
    zassert_equal(record_read(95, &fixture->record), -EINVAL);
    zassert_equal(record_read(2005, &fixture->record), -EINVAL);

    zassert_true(!record_shutdown());
}

/*
Test:
    - record survival after power cut
    - no new entries written after last journal commit

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)
    - initialize(wipe)
    - shutdown
    
Steps:
    1. runs basic_test_power_cut with write_count=32, read_count=32
    2. initialize
    3. EXPECT 32 entries
    4. shutdown
*/
ZTEST_F(basic_test, powercut_no_new_data)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());

    basic_test_power_cut(fixture, 32, 32, false);

    // todo: is this needed?
    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_equal(record_count(), 32);
    zassert_true(!record_shutdown());
}

/*
Test:
    - record survival after power cut
    - new entries written after last journal commit
    - only tail advanced

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)
    - initialize(wipe)
    - shutdown

Steps:
    1. runs basic_test_power_cut with write_count=36, read_count=36
    2. runs basic_test_power_cut with write_count=4, read_count=40
    3. runs basic_test_power_cut with write_count=4, read_count=44
    4. runs basic_test_power_cut with write_count=3, read_count=47
    5. initialize
    6. EXPECT 47 entries
    7. shutdown
*/
ZTEST_F(basic_test, powercut_new_data_tail)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());

    basic_test_power_cut(fixture, 36, 36, true);
    basic_test_power_cut(fixture, 4, 40, true);
    basic_test_power_cut(fixture, 4, 44, true);
    basic_test_power_cut(fixture, 3, 47, true);

    // todo: is this needed?
    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_equal(record_count(), 47);
    zassert_true(!record_shutdown());
}

/*
Test:
    - record survival after power cut
    - new entries added
    - no previous journal commit
    - no new journal commit

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)
    - initialize(wipe)
    - shutdown
    
Steps:
    1. runs basic_test_power_cut with write_count=4, read_count=4
*/
ZTEST_F(basic_test, powercut_new_data_no_commit)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));
    zassert_true(!record_shutdown());

    basic_test_power_cut(fixture, 4, 4, true);
}

/*
Test:
    - record survival after power cut
    - new entries written after last journal commit
    - both head and tail advanced

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)
    - initialize(wipe)
    - append 92 entries
    - shutdown

Steps:
    1. runs basic_test_power_cut with write_count=5, read_count=81
        - tail and head advanced
        - lowest number of entries appended to advance both        
        - still no journal commit
    2. initialize
    3. append 14 ( total = 95 )
    4. shutdown
    5. runs basic_test_power_cut with write_count=15, read_count=94
        - tail and head advanced
        - highest number of record appended to advance both
        - still no journal commit
*/
ZTEST_F(basic_test, powercut_new_data_wrapped)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE));

    basic_test_append_entries(fixture, 92);
    basic_test_check_entries(fixture);

    zassert_true(!record_shutdown(&fixture->cfg));

    basic_test_power_cut(fixture, 5, 81, true);

    zassert_true(!record_init(&fixture->cfg, 0));
    basic_test_append_entries(fixture, 14);
    zassert_true(!record_shutdown(&fixture->cfg));

    basic_test_power_cut(fixture, 15, 94, true);
}

/*
Test:
    - full record scan
    - tests scenario when tail didn't wrapped around yet

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)

Steps:
    1. run basic_test_full_scan with offset=16, seq=0 and write_count=60
        - this ensures head is ahead of tail
        - the slots [0, 16[ and slots [76, 96[ are unused
*/
ZTEST_F(basic_test, full_scan_ordered)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);

    basic_test_full_scan(fixture, 16, 0, 60);
}

/*
Test:
    - full record scan
    - tests scenario when tail didn't wrapped around yet
    - max capacity

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)

Steps:
    1. run basic_test_full_scan with offset=16, seq=0 and write_count=60
        - head(=0) ahead of tail(=0)
        - no search is done
*/
ZTEST_F(basic_test, full_scan_ordered_max_capacity)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);

    basic_test_full_scan(fixture, 0, 0, 96);
}

/*
Test:
    - full record scan
    - tail ahead of head(wrapped)
    - tests case when binary search can't find a pivot

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)

Steps:
    1. run basic_test_full_scan with offset=80, seq=0 and write_count=32
        - tail(=16) ahead of head(=80),
        - first pivot (1+95)/2 = 48
        - second pivot(33+63)/2 = 48
        - linear search stops when going forward
*/
ZTEST_F(basic_test, full_scan_wrapped_case_a)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    basic_test_full_scan(fixture, 80, 0, 32);
}

/*
Test:
    - full record scan
    - tail ahead of head(wrapped)
    - test case when binary search advances
    - test case when stops going forward and finds the lowest seq

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)

Steps:
    1. run basic_test_full_scan with offset=16, seq=0 and write_count=88
        - tail(=8) ahead of head(=16)
        - first pivot (1+95)/2 = 48
        - j=1, k=48
        - second pivot (1+48)/2 = 24
        - third pivot(1+24)/2 = 12
        - j=1, k=24
        - j=16, k=24

*/
ZTEST_F(basic_test, full_scan_wrapped_case_b)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    basic_test_full_scan(fixture, 16, 0, 88);
}

/*
Test:
    - full record scan
    - tail ahead of head(wrapped)
    - test case when binary search advances
    - test case when stops going backwards

Setup:
    - use 8 PAGEs for entries (8 * 16 = 128 entries)

Steps:
    1. run basic_test_full_scan with offset=112, seq=0 and write_count=96
        - tail(=80) ahead of head(=112)
        - first pivot (1+127)/2 = 64
        - j=65, k=127
        - second pivot (65+127)/2 = 96
        - j=97, k=127
        - j=97, k=97
*/
ZTEST_F(basic_test, full_scan_wrapped_case_c)
{
    //ztest_test_skip();

    basic_test_init(fixture, 10 * PAGE_SIZE);
    basic_test_full_scan(fixture, 112, 0, 96);
}

/*
Test:
    - full record scan
    - tail ahead of head(wrapped)
    - max capacity

Setup:
    - use 16 PAGEs for entries (16 * 16 = 256 entries)

Steps:
    1. run basic_test_full_scan with offset=112, seq=0 and write_count=256
        - tail(=112) ahead of head(=112)
        - binary search takes over
*/
ZTEST_F(basic_test, full_scan_wrapped_max_capacity)
{
    //ztest_test_skip();

    basic_test_init(fixture, 18 * PAGE_SIZE);
    basic_test_full_scan(fixture, 112, 0, 256);
}

/*
Test:
    - full record scan
    - tail ahead of head(wrapped)
    - sequence number wrapped

Setup:
    - use 6 PAGEs for entries (6 * 16 = 96 entries)

Steps:
    1. run basic_test_full_scan with offset=80, seq=MAX - 32 + 1 and write_count=56
        - tail(=40) ahead of head(=80)
        - first pivot (1+95)/2 = 48
        - j=33, k=63
        - second pivot (33+63)/2 = 48
        - j=63, k=63
*/
ZTEST_F(basic_test, full_scan_wrapped_seq_wrapped)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);
    basic_test_full_scan(fixture, 80, UINT32_MAX - 32 + 1, 56);
}

/*
Test:
    - full record scan
    - tail ahead of head(wrapped)
    - sequence number wrapped
    - test max capacity

Setup:
    - use 16 PAGEs for entries (16 * 16 = 256 entries)

Steps:
    1. run basic_test_full_scan with offset=240, seq=MAX - 32 + 1 and write_count=256
        - tail(=240) ahead of head(=240)
        - first pivot (1+255)/2 = 128
        - j=129, k=255
        - second pivot (129+255)/2 = 192
        - j=193, k=255
        - third pivot (191+255)/2 = 224
        - j=225, k=255
        - forth pivot (240+255)/2 = 240
        - j=225, k=240
        - fifth pivot (225 + 240)/2 = 232
        - j=233, k=240
        - fifth pivot (233 + 240)/2 = 236
        - j=237, k=240
        - sixth pivot (237 + 240)/2 = 238
        - j=239, k=240
        - seventh pivot (239 + 240)/2 = 239
        - j=240, k=240
*/
ZTEST_F(basic_test, full_scan_wrapped_seq_wrapped_max_capacity)
{
    //ztest_test_skip();

    basic_test_init(fixture, 18 * PAGE_SIZE);
    basic_test_full_scan(fixture, 240, UINT32_MAX - 32 + 1, 256);
}

/*
Test:
    - recoery with journal corruption

Setup:
    - use 8 PAGEs for entries (16 * 16 = 256 entries)
    - initialize(wipe)
    - shutdown

Steps:
    1. call basic_test_corrupt_journal with write_count = 80, check_count = 80
    2. call basic_test_corrupt_journal with write_count = 16, check_count = 96
    3. call basic_test_corrupt_journal with write_count = 1, check_count = 81 (wrap around)
    4. call basic_test_corrupt_journal with write_count = 14, check_count = 95
    5. call basic_test_corrupt_journal with write_count = 32, check_count = 95
*/

ZTEST_F(basic_test, corrupt_journal_around_tail)
{
    //ztest_test_skip();

    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->cfg.tail_offset = 80;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE | RECORD_CFG_FLAG_TAIL_OFFSET));
    zassert_true(!record_shutdown());

    basic_test_corrupt_journal(fixture, 80, 80);
    basic_test_corrupt_journal(fixture, 16, 96);
    basic_test_corrupt_journal(fixture, 1, 81);
    basic_test_corrupt_journal(fixture, 14, 95);
    basic_test_corrupt_journal(fixture, 32, 95);
}

/*
Test:
    - test recovery while corrupting both journal area and record area
    - during adding, corrupting and recycling due to overflow the set of all available entries
      is tracked
    - after each corruption cycle that entries available match the tracked set

Setup:
    - initialize with 6 PAGEs for entries(6 * 16 = 96 entries)
    - initialize(wipe, tail_offset = 80)
    - append 84 entries
    - shutdown

Steps:
    1. initialize
    2. check all entries are valid
    3. append up to 16 entries
    4. shutdown
    5. corrupt last journal
    6. corrupt up to 4 entries
    7. repeat from 1 several times
    8. initialize
    9. check all entries are valid
*/
ZTEST_F(basic_test, corrupt_journal_and_data)
{
    //ztest_test_skip();

    int rc;

    basic_test_init(fixture, 8 * PAGE_SIZE);

    fixture->first_seq = 1;
    fixture->next_seq = 1;

    fixture->cfg.tail_offset = 80;
    zassert_true(!record_init(&fixture->cfg, RECORD_CFG_FLAG_WIPE | RECORD_CFG_FLAG_TAIL_OFFSET));
    basic_test_append_entries(fixture, 84);
    zassert_true(!record_shutdown());

    int test_rounds = 32;

    for(int i = 0; i < test_rounds; ++i) {
        zassert_true(!record_init(&fixture->cfg, 0));

        basic_test_check_entries(fixture);

        const size_t add_count = rand() % 16;
        basic_test_append_entries(fixture, add_count);

        zassert_true(!record_shutdown());

        printf("corrupt journal tail\r\n");
        zassert_true(!record_corrupt(true, RECORD_CORRUPT_FLAG_TAIL, 0));

        const int corrupt_count = rand() % 4;
        for (int k = 0; k < corrupt_count; ++k) {
            rc = basic_test_corrupt_entry(fixture);
            zassert_true((rc >= 0) || (rc == -RECORD_ERR_READ_CHECK));
        }
    }
    
    zassert_true(!record_init(&fixture->cfg, 0));
    basic_test_check_entries(fixture);
    zassert_true(!record_shutdown());
}

///////////////////////////////////////////////////////////////////////////////
///////////////////////////////////////////////////////////////////////////////

/*
Test:
    - full record scan, use larger number of entries
    - tail ahead of head(wrapped)

Setup:
    - use 512 PAGEs for entries (512 * 16 = 8192)

Steps:
    1. run basic_test_full_scan with offset=n-128, seq = 0 write_count=8000
        - the binary search will end up in doing a linear scan after wipe
        - on subsequent boot the full scan kicks in
    2. initialize(no full scan)
        - minimal probes needed as head and tail are accurate
    3. shutdown
*/
ZTEST_F(basic_test, performance_check)
{
    //ztest_test_skip();

    const size_t cap = 8192;

    const size_t page_count = cap * RECORD_ENTRY_SIZE / PAGE_SIZE + JOURNAL_PAGE_COUNT;

    basic_test_init(fixture, page_count * PAGE_SIZE);

    printf("full scan - limit\r\n");
    basic_test_full_scan(fixture, cap - 128, 0, 8000);

    printf("normal boot - non limit\r\n");
    zassert_true(!record_init(&fixture->cfg, 0));
    zassert_true(!record_shutdown());
}
