/*
 * Copyright (c) 2025 Bogdan Petrica
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef __RECORD_H__
#define __RECORD_H__

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#define DEFAULT_PAGE_SIZE           4096        //< page size in bytes
#define RECORD_ENTRY_SIZE            256        //< record entry size in bytes
#define RECORD_MIN_PAGE_COUNT          2        //< minimum number of pages for records
#define JOURNAL_ENTRY_SIZE            16        //< journal entry size in bytes
#define JOURNAL_PAGE_COUNT             2        //< number of journal pages
#define JOURNAL_COMMIT_PERIOD         16        //< number of successful record entry appends between journal entry appends

/*
Param properties:
    1. PAGE_SIZE % RECORD_ENTRY_SIZE == 0       //< Align entries in pages
    2. RECORD_ENTRY_SIZE % WRITE_SIZE == 0      //< Ensure writes are aligned
    3. RECORD_MAX_COUNT <= UINT32_MAX / 2       //< Needed for locating the head and tail
    4. PAGE_SIZE % JOURNAL_ENTRY_SIZE == 0      //< Align journal entries in pages
    5. JOURNAL_ENTRY_SIZE % WRITE_SIZE == 0     //< Ensure writes are aligned
    6. JOURNAL_MAX_COUNT <= UINT16_MAX / 2      //< Needed for locating the head and tail

File system capacities:
    1. RECORD_MAX_SIZE  = (UINT32_MAX / 2 + 1)* RECORD_ENTRY_SIZE(256b) = 2^31 * 2^8 = 2^39     = 512 GB
    2. JOURNAL_MAX_SIZE = (UINT16_MAX / 2 + 1) * JOURNAL_ENTRY_SIZE(16b)                        = 512 KB

Wear performance calculations:
    For every JOURNAL_ENTRY_SIZE(16b) there are RECORD_ENTRY_SIZE(256b) * JOURNAL_COMMIT_PERIOD(16b) writes.

    Example calculation for a TOTAL_SIZE = 8MB.

    (record area size) / (journal area size) = 8MB/8KB = 1024
        -  Record area wears out slower by a factor of 1024

    For every 4096b record write there is a 16b journal write
        - Virtual journal area is 4096b/16b = 256 times larger than record area

    (record area size) / (virtual journal area)  8MB/(256 * 8KB) = 1024 / 256 = 4
        - The journal is written 4x more than the record area
*/

// Use at least two pages for each area to avoid losing data due to erases
_Static_assert(RECORD_MIN_PAGE_COUNT >= 2);
_Static_assert(JOURNAL_PAGE_COUNT >= 2);

#define RECORD_MAX_COUNT            (UINT32_MAX/2 + 1)
#define RECORD_MAX_SIZE             ((uint64_t)RECORD_MAX_COUNT * RECORD_ENTRY_SIZE)

#define JOURNAL_MAX_COUNT           (UINT16_MAX/2 + 1)
#define JOURNAL_MAX_SIZE            (JOURNAL_MAX_COUNT * JOURNAL_ENTRY_SIZE)

_Static_assert(JOURNAL_PAGE_COUNT * JOURNAL_ENTRY_SIZE <= JOURNAL_MAX_SIZE);

#define RECORD_MAGIC                0xdeadbeef
#define JOURNAL_MAGIC               0xbeef

/*
Record configuration flags:
    - RECORD_CFG_FLAG_FULL_SCAN
        - forces full record area scan, regardless of journal hint
    - RECORD_CFG_FLAG_WIPE
        - writes 0 over the whole flash region defined by cfg.off and cfg.size
    - RECORD_CFG_FLAG_TAIL_OFFSET
        - forces a particular tail head and tail position for record area
        - must be used with RECORD_CFG_FLAG_WIPE
        - used for testing
    - RECORD_CFG_FLAG_NEXT_SEQ
        - forces a particular next_seq for record area
        - must be used with RECORD_CFG_FLAG_WIPE
        - used for testing
*/
#define RECORD_CFG_FLAG_FULL_SCAN   (1 << 0)
#define RECORD_CFG_FLAG_WIPE        (1 << 1)
#define RECORD_CFG_FLAG_TAIL_OFFSET (1 << 2)
#define RECORD_CFG_FLAG_NEXT_SEQ    (1 << 3)

/*
Record corruption flags:
    - RECORD_CORRUPT_FLAG_HEAD
        - offset is from the head
        - 0 is the oldest entry, record_count() - 1 is the newest entry
    - RECORD_CORRUPT_FLAG_TAIL
        - offset is from the tail
        - 0 is the newest entry, record_count() - 1 is the oldest entry
*/
#define RECORD_CORRUPT_FLAG_HEAD    (1 << 0)
#define RECORD_CORRUPT_FLAG_TAIL    (1 << 1)

/*
Record specific errors:
    - RECORD_ERR_SEQ_INVALID
        - used during recovery
        - it indicates sequences are out of order
    - RECORD_ERR_READ_CHECK
        - error while reading
        - indicates CRC or magic check failure
    - RECORD_ERR_WRITE_CHECK
        - error while writing
        - indicates CRC check check failure
    - RECORD_ERR_JOURNAL_INVALID
        - used during recovery
        - indicates that most recent journal hint is not valid and is discarded
    - RECORD_ERR_RECOVERY
        - general recovery error
        - write operations prohibited
        - operator intervention needed
*/
#define RECORD_ERR_BASE             1000
#define RECORD_ERR_SEQ_INVALID      (RECORD_ERR_BASE + 0)
#define RECORD_ERR_READ_CHECK       (RECORD_ERR_BASE + 1)
#define RECORD_ERR_READ_EMPTY       (RECORD_ERR_BASE + 2)
#define RECORD_ERR_WRITE_CHECK      (RECORD_ERR_BASE + 3)
#define RECORD_ERR_JOURNAL_INVALID  (RECORD_ERR_BASE + 4)
#define RECORD_ERR_RECOVERY         (RECORD_ERR_BASE + 5)

#define RECORD_BOOT_FLAG_DIRTY      (1 << 0)

struct record_hdr {
    uint32_t crc;
    uint32_t magic;
    uint32_t seq;
};

struct record {
    struct record_hdr hdr;
    uint8_t raw[RECORD_ENTRY_SIZE - sizeof(struct record_hdr)];
};

_Static_assert(sizeof(struct record) == RECORD_ENTRY_SIZE);

struct journal_entry {
    uint16_t    crc;
    uint16_t    magic;
    uint16_t    seq;
    uint16_t    flags;
    uint32_t    tail;
    uint32_t    head;
};

_Static_assert(sizeof(struct journal_entry) == JOURNAL_ENTRY_SIZE);

struct record_cfg {
    const struct device*    dev;
    // off and size must be multiple of page_size
    // size must be large enough to accommodate (JOURNAL_PAGE_COUNT + RECORD_MIN_PAGE_COUNT) pages
    off_t                   off;
    size_t                  size;

    // page_size must be multiple of 4096 and multiple of write_size
    size_t                  page_size;

    // write_size must be lower or equal to JOURNAL_ENTRY_SIZE and RECORD_ENTRY_SIZE
    size_t                  write_size;

    // used for testing when calling record_init() with (flags & RECORD_CFG_FLAG_TAIL_OFFSET)
    // no check is done on the actual tail_offset value, the modulo number of records is used
    size_t                  tail_offset;
    uint32_t                next_seq;
};

struct record_status {
    // Combination of RECORD_BOOT_FLAG_*
    int flags;
};

/**
 * @brief              Initializes record 
 * 
 * @param cfg          record_cfg structure pointer, must be valid
 * @param flags        combination of RECORD_CFG_FLAG_*
 * @return int         0                       if successful
 *                     -ENODEV                 when dev is not initialized
 *                     -EINVAL                 when called with invalid arguments
 *                     -ENOTSUP                when called with unsupported arguments
 *                     -ENOMEM                 failed to allocate memory
 *                     -RECORD_ERR_RECOVERY    no recovery was possible
 *                     error codes from flash_*() calls
 */
int record_init(struct record_cfg* cfg, int flags);

/**
 * @brief              Flushes the journal area cleanly, after returns the record_*() functions
 *                     are not available with exception of record_corrupt().
 * 
 *                     The record is considered not initialized even when the function
 *                     reports failure.
 * 
 * @return int         0                               if successful
 *                     -RECORD_ERR_WRITE_CHECK         when write check failed during journal commit
 *                     error codes from flash_*() calls
 */
int record_shutdown();

/**
 * @brief              Appends an entry to record area, potentially erasing the older
 *                     entries to accommodate the new one. The function either succeeds
 *                     to write and check the data was written or reports failure.
 *
 *                     Currently the number of entries skipped due to write failure is
 *                     up to the number of entries per page size, this is
 *                     ( page size ) / ( RECORD_ENTRY_SIZE ). For a typical 4096 page size it
 *                     gives: 4096 / 256 = 16 retries.
 * 
 *                     In case of failure to append a subsequent append() operation is
 *                     very likely to fail again as probably the flash region is
 *                     corrupted and the write never goes back more than retry_count
 *                     past the most recent tail.
 * 
 * @param src          Pointer to record structure, the hdr member is overriden by append, only
 *                     the raw member will be untouched.
 * @return int          0                               if successful
 *                      -EINVAL                         when called with a null pointer
 *                      -RECORD_ERR_WRITE_CHECK         when fails to write an entry that can be checked after
 *                                                      exhausting the retries
 *                      error codes from flash_*() calls
 */
int record_append(struct record* src);

/**
 * @brief              Returns the number of entries that can be read with record_read()
 *                     can be used with entry in [0, record_count()[ to read a particular record.
 * 
 * @return uint32_t    The number of records available to read.
 */
uint32_t record_count();

/**
 * @brief               Reads the entry indexed by the argument 'entry'.
 * 
 * @param offset        The logical record id, across multiple record_append() calls the
 *                      the logical record ids are not preserved, a new record_count() call
 *                      has to be made. Valid values are in the domain [0, record_count()[.
 * @param dst           Pointer to record structure where to store the result.
 * @return int          0                               if successful
 *                      -EINVAL                         if record is not in the [0, record_count()[ interval
 *                      -EINVAL                         if dst is null
 *                      -RECORD_ERR_READ_CHECK          when the record indexed by the logical record id can be read
 *                                                      but the data is invalid
 *                      error codes from flash_*() calls
 */
int record_read(uint32_t offset, struct record* dst);

/**
 * @brief               Reads record_status and fills the record_status structure
 *                      passed as pointer.
 * 
 * @param status        Pointer to record_status.
 * 
 * @return int          0           if successful
 *                      -EINVAL     when status is null
 */
int record_get_status(struct record_status* status);

/**
 * @brief                           Corrupts a given record area or journal area entry entry.
 *                                  No validation is done when reading the entry as it is done with
 *                                  record_read().
 *
 *                                  Currently only works with NOR flash, corruption is done by
 *                                  finding any non 0 byte and turn it to zero.
 * 
 *                                  Used for testing.
 * 
 *                                  Can be called after record_shutdown() in order to facilitate
 *                                  testing.
 * 
 * @param journal_else_record       True for journal corruption, false for record corruption.
 * @param flag                      One of RECORD_CORRUPT_FLAG_HEAD or RECORD_CORRUPT_FLAG_TAIL
 * @param offset                    Valid logical entry id.
 * @return int                      0                   if corruption is successful
 *                                  -EINVAL             when called with invalid flag or offset
 *                                  -ENOENT             corruption
 *                                  error codes from flash_*() calls
 *                                  
 */
int record_corrupt(bool journal_else_record, int flag, size_t offset);

/**
 * @brief               Used for testing.
 * 
 * @return uint16_t     Number of available journal entries in the journal area.
 */
uint16_t record_journal_count();

/**
 * @brief               Used for testing.
 * 
 * @return uint32_t     Number of record entries lost due to queue wrap around.
 */
uint32_t record_lost_count();

#endif // #ifndef __RECORD_H__
