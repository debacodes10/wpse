# Physical Redo WAL Design

This design adds physical redo logging to the versioned 4 KiB page store. It does not add a free list, undo logging, multi-threading, or group commit. A transaction is a set of complete page images produced by one serialized storage operation, including leaf/internal split pages, overflow pages, and metadata when the root changes.

Until this design is implemented, a crash during a multi-page insert or split can leave the tree inconsistent. The current checksum and LSN fields are reserved and are not yet populated or verified.

## WAL File and Encoding

The WAL is a separate file adjacent to the database, conventionally `engine.db.wal`. All integer fields are unsigned and explicitly encoded in network byte order. No C structure is written directly to disk. WAL records are concatenated without padding.

The fixed record header is 44 bytes:

| Offset | Bytes | Field | Meaning |
| ---: | ---: | --- | --- |
| 0 | 4 | Magic | Constant `WPWL` (`0x5750574c`). |
| 4 | 2 | Version | WAL record format version, initially `1`. |
| 6 | 2 | Type | `1` = page image, `2` = commit. |
| 8 | 4 | Record length | Header plus payload, in bytes. |
| 12 | 8 | LSN | Strictly increasing log sequence number for this record. |
| 20 | 8 | Transaction ID | Monotonically increasing ID; same for all records in a transaction. |
| 28 | 8 | Page ID | Target page for an image; all bits one for a commit record. |
| 36 | 4 | Payload length | Bytes following this header. |
| 40 | 4 | Record checksum | CRC-32C over the complete record with this field zeroed. |

A page-image record has a payload length and record length of exactly 4096 and 4140 bytes respectively. Its payload is the entire serialized database page after its page LSN and page checksum have been filled in. It has exactly one final image per target page per transaction; duplicate page IDs in one transaction are invalid. Page ID 0 is valid for metadata, and all page IDs must pass the database page-bound checks before replay.

A commit record has a 28-byte payload and a record length of 72 bytes:

| Payload offset | Bytes | Field | Meaning |
| ---: | ---: | --- | --- |
| 0 | 4 | Image count | Number of page-image records in this transaction; must be nonzero. |
| 4 | 4 | Reserved | Must be zero. |
| 8 | 8 | First image LSN | LSN of the first image record in this transaction. |
| 16 | 8 | Last image LSN | LSN of the last image record in this transaction. |
| 24 | 4 | Transaction digest | CRC-32C of the ordered 32-bit record-checksum values of the page images. |

The checksum covers the header (checksum bytes zero) and full payload. Commit and image records use the same transaction ID. LSNs are globally increasing across image and commit records. Gaps are invalid. The commit LSN is greater than the last image LSN. The transaction digest is computed over ordered record-checksum values encoded as four-byte big-endian integers.

Only one transaction may be in flight in this single-threaded design. Thus WAL transactions are contiguous: page images followed by one commit record. Empty transactions, interleaved IDs, missing images, duplicate image page IDs, mismatched LSN bounds, bad digests, unknown types/versions, and invalid lengths are rejected.

## Page Checksums and LSNs

The existing common page header is 24 bytes. Its checksum field is the four bytes at offset 8; its LSN is the eight bytes at offset 16. The page checksum is CRC-32C (Castagnoli, reflected polynomial `0x82F63B78`, initial and final XOR `0xFFFFFFFF`) over all 4096 bytes with the checksum field zeroed. The reserved word at offset 12 remains zero. The page format version does not change: these fields were reserved for this use.

Before logging an image, the transaction assigns that image record's LSN to the page's offset-16 LSN field, zeros offset 8, computes the page CRC-32C, and writes the checksum at offset 8. The WAL record checksum is separate and protects the record framing and payload. On disk reads, the page checksum must validate before interpreting page-specific fields.

During recovery, a valid database page with LSN greater than an image's LSN is already newer and is not overwritten. If the page is absent, malformed, has a bad page checksum, or has an older LSN, recovery writes the full image. If page and image LSNs match but checksums differ, recovery rewrites the WAL image; the WAL is authoritative for that LSN. This makes replay idempotent and repairs a torn database page.

The metadata page's LSN also stores the checkpoint high-water LSN. A checkpoint updates it to the last committed LSN included in the checkpoint, recomputes its page checksum, and fsyncs the database before WAL truncation. After restart, the initial next LSN is greater than both the metadata checkpoint LSN and any valid WAL LSN.

## Commit and Acknowledgement Ordering

For one mutation:

1. Serialize and validate all affected pages in memory. Assign unique page-image LSNs and checksums. Do not write database pages yet.
2. Append every page-image record, then its commit record, to the WAL using a write-all loop. A short write is continued from the unwritten byte; `EINTR` retries; a zero write is treated as `EIO`.
3. Call `fsync` on the WAL and require success.
4. **Only after the WAL fsync returns success may the server queue a success response to the client.** At that point the transaction is committed and recoverable even if no database page has been written. The response frame then reports success with the normal operation result.
5. Apply the full page images to the database using checked write-all `pwrite` loops. The operation must not alter or omit a committed WAL image.
6. Do not require a database fsync per transaction. The committed WAL is the durability source; checkpointing eventually makes database pages independently durable.

A successful response means the complete commit record crossed a successful WAL fsync. It does not mean the database pages have been checkpointed. If post-WAL database writes fail, the operation remains committed: do not report a rollback or append a compensating record. Stop accepting new mutations, preserve the WAL, and recover before serving again. The queued success may not reach the peer if the process or connection fails, so a client that sees no response after a failure has an ambiguous outcome; retry semantics must account for that. Client-visible idempotency keys are outside this design.

The server is single-threaded. A WAL fsync blocks the epoll loop, delaying unrelated clients. This per-mutation latency is accepted initially; group commit is explicitly deferred.

## File Creation and Failure Handling

Create a missing database or WAL with exclusive creation first, then open existing files normally when they already exist. Use restrictive permissions. For each newly created file:

1. Initialize the file and check every write and fsync result.
2. Open its containing directory with `O_DIRECTORY` and fsync that directory so the new directory entry is durable. For a path without a slash, the parent is `.`; for a root-level path, it is `/`.
3. If the database and WAL have different parents, sync both parents independently.

The new database's metadata and initial root leaf are written as a bootstrap transaction using the same full-page-image, commit, and WAL-fsync order. Until that transaction is committed, no database page image is written. If a crash leaves zero-length database/WAL files, startup may initialize them again. If a committed bootstrap exists, recovery installs it.

Handle failures as follows:

- **Short WAL writes:** loop until complete, handling `EINTR`; zero progress is an error. A partial record is never considered a commit.
- **Short database writes:** loop `pwrite` until the complete page image is written, handling `EINTR`; zero progress is `EIO`. A short page write after commit leaves the WAL authoritative and requires recovery before more mutations.
- **`ENOSPC` or another append error before WAL fsync:** do not write database pages and do not queue success. Best-effort truncate back to the transaction's starting offset and fsync the WAL. If cleanup fails, mark the engine recovery-required/read-only and preserve the log for startup recovery.
- **WAL fsync failure:** do not write database pages and do not queue success. Durability is uncertain: a valid commit may nevertheless be present after reboot. Stop accepting mutations; startup scans and applies only records that validate and have a complete commit.
- **Database page write error after WAL fsync:** the transaction is already committed. Do not remove/truncate the WAL. Stop further mutations and recover from the log. A success response was eligible to be queued at step 4.
- **Database or WAL fsync failure during initialization/checkpoint:** report failure, do not claim the operation/checkpoint durable, and retain enough WAL state to recover. Never truncate the only durable copy of committed changes.
- **Directory open/fsync failure after file creation:** do not acknowledge initialization or transactions that depend on the new file. Enter recovery-required state; the file entry's persistence is uncertain.
- **Close errors:** report them and fail shutdown/checkpoint status. A close error does not retroactively revoke a transaction whose WAL fsync succeeded.

Do not continue accepting writes after an uncertain WAL append/fsync or failed database application. That avoids appending later transactions behind a malformed/ambiguous tail and keeps recovery order unambiguous.

## Recovery

Recovery runs before the database tree is opened or clients are accepted. It scans from WAL byte offset zero and validates each complete record's magic, version, type, lengths, checksum, monotonically increasing LSN, page ID, and transaction ordering.

For each contiguous transaction, hold page images pending in memory until a valid commit record confirms image count, LSN range, and digest. Apply only fully committed transactions, in WAL order. For each image, validate its page image checksum, format version/type, and page-specific bounds before writing. Use the page LSN comparison described above. After applying committed images, fsync the database before allowing service.

When a valid metadata checkpoint LSN is available, committed WAL transactions at or below it have already been made durable in the database and are skipped. If the metadata page is absent or fails checksum/format validation, do not trust a checkpoint value; replay every valid committed transaction still present in the WAL. Recovery always runs before normal metadata/tree validation.

Stop scanning at the first partial header, partial payload, invalid length, unknown record, bad checksum, sequence error, malformed transaction, or invalid commit. Discard the pending uncommitted transaction and all later bytes. A valid commit before the bad record remains committed and is replayed. After replay and database fsync, truncate the WAL to the end of the last committed transaction that was successfully considered, then fsync the WAL. If recovery is interrupted before truncation, rerunning it is safe: page LSNs make the already-applied images idempotent. If recovery is interrupted during page application, the WAL remains and the next recovery applies missing or torn pages.

Never trust a page identifier or payload length from the WAL until record checksum and structural bounds have been checked. Recovery must not allocate unbounded memory from WAL-provided lengths; cap a transaction's image count and bytes to the maximum supported storage transaction, or stream validated images to a bounded temporary/spool strategy while retaining commit verification.

## Checkpoint

Checkpoint is serialized with transactions:

1. Ensure every committed transaction through checkpoint LSN `C` has had all page images applied.
2. Set the metadata page LSN to `C`, recompute its page checksum, and write the metadata page.
3. **Fsync the database and require success before touching the WAL.**
4. Truncate the WAL to zero and fsync the WAL. Keep the metadata checkpoint LSN as the restart high-water mark.

If the database fsync fails, leave the WAL intact. If a crash occurs after database fsync but before or during WAL truncation, recovery sees the metadata checkpoint LSN and skips records at or below it; replay remains safe. If truncation or its fsync fails, retain/scan whatever WAL remains and do not claim that checkpoint cleanup completed. An implementation may instead rotate WAL files, but rename-based rotation must fsync the parent directory and preserve an equivalent durable checkpoint protocol.

## Crash-Point Matrix

| Crash point | Durable state that may be present | Expected recovery result |
| --- | --- | --- |
| Before DB/WAL creation | No files or previous files only | Start from prior database, or initialize a new empty database. |
| After creating a file, before file/parent-directory fsync | File contents or directory entry may disappear | No transaction acknowledged; reopen what exists, recreate missing files, and sync parent before use. |
| After file and parent-directory fsync, before bootstrap WAL append | Durable empty files | Initialize bootstrap transaction on next startup. |
| During a page-image WAL record append | Partial/torn record at tail | Stop at that record; discard transaction; no DB page was written and no success was queued. |
| After all image records, before commit append | Valid uncommitted images | Ignore them; no DB page was written and no success was queued. |
| During commit-record append | Torn commit | Ignore its transaction; no DB page was written and no success was queued. |
| After complete commit append, before WAL fsync | Commit may or may not survive | No success was queued and no DB page was written. If complete valid commit survives, recovery applies it; otherwise it is discarded. Client outcome is ambiguous. |
| During/after WAL fsync with fsync error | Commit durability uncertain | No success is queued and no DB page is written. Recovery applies only if the complete commit validates. |
| After successful WAL fsync, before success is queued | Fully committed WAL; database pages old | Recovery applies transaction. Client may not have received an acknowledgement; retry outcome is ambiguous. |
| After success is queued, before/during DB page writes | Fully committed WAL; zero or some new pages | Recovery redoes all images; already written pages are skipped/repaired by LSN/checksum. The transaction is committed. |
| After all DB page writes, before any database fsync | Fully committed WAL; page-cache state may be partial/lost | Recovery redoes images from WAL. |
| During checkpoint metadata write/fsync, before successful DB fsync | WAL intact; checkpoint metadata may be old/torn/new | Recovery validates metadata if possible, otherwise replays WAL conservatively; WAL is not truncated. |
| After successful checkpoint DB fsync, before WAL truncation | Durable checkpointed DB and old WAL | Recovery skips records through checkpoint LSN; later records replay. |
| During WAL truncation or before its fsync | Durable DB; WAL may be full, partial, or empty | Skip replayed records through metadata checkpoint LSN. Repeated recovery is safe. |
| After WAL truncate fsync | Durable checkpointed DB and empty WAL | Open database directly at checkpoint LSN. |
| During recovery scan, before applying a committed transaction | Original DB plus intact WAL | Restart scan; no database page was changed by the interrupted scan. |
| During recovery application, after any individual page image | Mix of old/new database pages plus intact WAL | Restart; page LSN/checksum comparison reapplies missing or torn images and skips valid images already installed. |
| After recovery applies all committed images, before database fsync | Page cache may contain all or only some recovered pages; WAL intact | Restart; replay the same committed images idempotently. |
| During recovery database fsync, before success | WAL intact; database durability uncertain | Restart recovery and reapply/verify all committed images. |
| After recovery database fsync, before WAL truncation | Durable recovered DB and intact WAL | Restart; page LSNs make replay a no-op, then truncate only after another successful DB fsync. |
| During recovery WAL truncation/fsync | Durable recovered DB; WAL may be old, partial, or empty | Restart; checkpoint LSN filters old transactions and valid later commits replay. |
| After response bytes are sent | Commit was WAL-fsynced before it was queued | Operation is committed; recovery replays if database pages were not checkpointed. |

## Deterministic Fault-Injection Plan

Add test-only hooks around WAL/database/file operations; production builds must not expose environment-controlled crash behavior. Each hook should support fail-before, short-write-after-N-bytes, `EINTR`, `ENOSPC`, `EIO`, and `SIGKILL` at a named occurrence. Record the hook name and occurrence in the test result so a failure is reproducible.

1. For WAL creation, fail each open, file fsync, directory open, and directory fsync. Verify no success response and that restart either sees a durable file or safely recreates it.
2. For every byte boundary in the 44-byte header, 4096-byte image, commit header, and commit payload, force a short/torn append and `kill -9`. Restart; verify the transaction is absent unless a complete valid commit survived.
3. Kill after each complete image record, before commit, during commit, immediately before WAL fsync, and immediately after successful WAL fsync. Verify only complete committed transactions recover and acknowledgements obey the fsync point.
4. Inject a short database `pwrite`, `ENOSPC`, and `EIO` after WAL fsync for each page in a split plus overflow chain. Verify the committed operation recovers fully, no later write is accepted before recovery, and a response is never misreported as rollback.
5. Kill after each database page write, after the last page write, and during database fsync. Restart repeatedly; verify pages converge to the committed full images and `btree_check` passes.
6. For checkpointing, kill before metadata write, during metadata write, during database fsync, after database fsync, at each WAL truncate boundary, and during WAL fsync. Verify committed data remains present and LSN replay is idempotent.
7. Run recovery, `kill -9` it after each replayed page and before/after WAL truncation, then run recovery repeatedly. The final key/value set, root, sibling links, overflow chains, page checksums, and page LSNs must be identical on every run.
8. Corrupt/truncate one WAL field at a time: magic, version, type, record/payload length, LSN, txid, page ID, record checksum, image checksum, commit count/range/digest. Recovery must stop at the first invalid record, apply only earlier committed transactions, discard pending images, and never follow an invalid page ID.
9. Verify client-visible semantics: no success before WAL fsync; every received success corresponds to a valid committed transaction; a lost response after WAL fsync may still leave a committed operation, as documented.

The tests must use temporary database/WAL paths, deterministic seeds, and fresh server processes. Keep the single-threaded epoll loop blocked on each WAL fsync for this first implementation; measure the latency impact, but defer group commit and background checkpointing to a later phase.
