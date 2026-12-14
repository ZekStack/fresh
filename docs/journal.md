# Journal pages

Fresh appends one page at a time to each model's `journal.log`. A page
contains up to 16 records and up to 32 KiB of MessagePack payload. A single
larger record can occupy its own page if the configured record limit allows
it. A flush that spans several pages can leave a committed prefix after a
power loss. There is no cross-page or cross-model transaction.

The writer appends the page header and all records, syncs the file, appends
the commit marker, then syncs and closes the file. Only then does it retire
the pending records. If the last sync fails, a reboot can still find the
complete page on disk. A live retry checkpoints the current model before
appending again, which prevents duplicate stream entries.

## Version 4 wire format

All integers are little-endian. Checksums use CRC-32/ISO-HDLC. A chained CRC
continues the preceding CRC with the specified bytes.

| Part | Bytes | Fields in order |
| --- | ---: | --- |
| Page header | 20 | `FRJL`, version (2), zero (1), record count (1), file offset of this header (8), CRC (4) |
| Record header | 16 | `FR`, zero-based index (1), operation (1), payload size (4), payload CRC (4), chained CRC (4) |
| Record payload | variable | MessagePack record including the sequence and operation |
| Commit marker | 12 | `FCMT`, last chained CRC (4), CRC of the preceding 8 marker bytes (4) |

The page header CRC covers the model's storage ID bytes without a terminator
followed by the first 16 header bytes. Each record header CRC continues the
previous header CRC with the first 12 bytes of this header, including the
CRC of its payload. The first record continues the page header CRC. Free
space checks account for 32 bytes per page plus 16 bytes per record in
addition to the payloads.

## Recovery

Recovery validates and stages one page at a time. It checks the storage ID
binding, offset, frame sizes, operation, checksums, sequence order, record
contents and entire commit marker before applying any change. Sequences can
have gaps because several models share the sequence allocator. Records
already covered by a snapshot are skipped after validation.

If EOF interrupts a valid frame prefix, Fresh discards the entire unfinished
page, reports `LoadedWithRecoveredJournal` and requires a snapshot before
the next append. A mismatched partial marker, invalid framing, unsupported
version, failed checksum or evidence of a commit inside a short payload
returns `CorruptData`. Loading leaves the journal untouched. Short reads
within the file's reported size are I/O errors. Allocation failures propagate
as `OutOfMemory`.

The offset check detects missing or reordered interior pages. Loss of a
whole suffix exactly at a page boundary is indistinguishable from an earlier
clean end of file. Durability also depends on the storage backend and device
honoring sync operations. CRCs detect accidental damage and provide no
cryptographic protection.
