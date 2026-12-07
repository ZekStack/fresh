#pragma once

#if defined(FRESH_TESTING)
#include <cstddef>

// The next durable-slot serialization simulates a preflight measurement mismatch.
void FreshTestInjectPersistedSizeMismatch();
// Fail verification once after a durable slot has been written and synced.
void FreshTestInjectDurableVerificationFailure();
// Interrupt a record in the next journal page after writing part of its header.
void FreshTestInjectPartialJournalWrite(std::size_t record);
// Report failure after syncing a page that may already be durable.
void FreshTestInjectJournalSyncFailure();
std::size_t FreshTestJournalSyncCount();
// One-shot callback immediately before building a checkpoint.
void FreshTestBeforeCheckpoint(void (*callback)());
#endif
