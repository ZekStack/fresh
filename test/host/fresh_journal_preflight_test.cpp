#include <Fresh.h>
#include <FreshFile.h>
#include <FreshRestoreTesting.h>
#include <map>
#include <internal/FreshInternal.h>
#include <internal/FreshMemory.h>
#include <internal/FreshPersistenceTesting.h>

#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <future>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

class HostStorage : public FreshStorage {
  public:
    explicit HostStorage(const std::string &path)
        : FreshStorage(FreshStorageType::Custom, path.c_str(), 32) {
        std::filesystem::create_directories(path);
    }
    const char *name() const override { return "host-posix"; }
    FreshStorageInfo info() const override {
        FreshStorageInfo out;
        out.type = FreshStorageType::Custom;
        out.state = state();
        out.freeBytes = 1024ULL * 1024 * 1024;
        out.totalBytes = out.freeBytes;
        return out;
    }
  protected:
    FreshResult mount() override {
        setState(FreshStorageState::Mounted);
        return FreshResult::success();
    }
    FreshResult unmount() override {
        setState(FreshStorageState::Uninitialized);
        return FreshResult::success();
    }
    FreshResult readInfoBackend(FreshStorageInfo &out) const override {
        out = info();
        return FreshResult::success();
    }
};

void check(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}
void ok(const FreshResult &result, const char *what) {
    check(static_cast<bool>(result), std::string(what) + ": " + result.message);
}
void ok(const FreshModelResult &result, const char *what) {
    check(static_cast<bool>(result), std::string(what) + ": " + result.message);
}
FreshConfig testConfig() {
    FreshConfig cfg;
    cfg.syncIntervalMS = 60000;
    cfg.snapshotRecordThreshold = 1000;
    return cfg;
}

void testMutations(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    ok(db.init("/journal", cfg, std::make_unique<HostStorage>(path)), "init");
    auto items = db.createModel("Items");
    auto audit = db.createModel("Audit", FreshModelType::Stream);
    ok(items, "create Items");
    ok(audit, "create Audit");
    for (const char *id : {"one", "two", "three"}) {
        JsonDocument doc;
        doc["_id"] = id;
        doc["value"] = 1;
        ok(items.model.create(doc), "create");
    }
    size_t auditCount = 0;
    auto appendAudit = [&] {
        JsonDocument entry;
        entry["ordinal"] = ++auditCount;
        ok(audit.model.append(entry), "interleaved append");
    };
    ok(items.model.setValidator(FreshResultValidator(
        [&](const JsonDocument &) -> FreshValidationResult {
            appendAudit();
            return {.result = true, .message = "ok"};
        }
    )), "set validator");

    JsonDocument patch;
    patch["value"] = 2;
    ok(items.model.updateById("one", patch), "updateById");
    JsonDocument replacement;
    replacement["value"] = 3;
    ok(items.model.replaceById("two", replacement), "replaceById");
    JsonDocument batchPatch;
    batchPatch["tag"] = "checked";
    auto batch = items.model.update(
        [&](const JsonDocument &) { appendAudit(); return true; },
        batchPatch, FreshReturn::ChangedDocs
    );
    ok(batch, "update batch");
    check(batch.affectedCount == 3, "batch count differs");
    auto deleted = items.model.deleteMany([&](const JsonDocument &doc) {
        appendAudit();
        return std::strcmp(doc["_id"] | "", "two") == 0;
    });
    ok(deleted, "deleteMany");
    check(deleted.affectedCount == 1, "batch delete count differs");
    ok(items.model.deleteById("three"), "deleteById");
    auto surviving = items.model.findById("one");
    ok(surviving, "read surviving document");
    check((surviving.doc["value"] | 0) == 2, "update missing");
    check(std::strcmp(surviving.doc["tag"] | "", "checked") == 0, "batch patch missing");
    check(auditCount >= 5, "no cross-model interleaving");
    ok(db.forceSync(), "test durability boundary");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "deinit");

    Fresh restored;
    ok(restored.init("/journal", cfg, std::make_unique<HostStorage>(path)), "reopen");
    auto recovered = restored.model("Items").findById("one");
    ok(recovered, "read recovered document");
    check((recovered.doc["value"] | 0) == 2, "recovered value differs");
    check(std::strcmp(recovered.doc["tag"] | "", "checked") == 0, "recovered tag differs");
    for (const char *id : {"two", "three"}) {
        auto missing = restored.model("Items").findById(id);
        check(!missing && missing.status == FreshStatus::DocumentNotFound,
              "deleted record reappeared");
    }
    auto log = restored.model("Audit").listRecords();
    ok(log, "recovered audit");
    check(log.affectedCount == auditCount, "interleaved audit records lost");
    ok(restored.deinit(FreshDeinitOptions{.sync = false}), "deinit restored");
}

void testUpdatePatchStringOwnership(const std::string &path) {
    Fresh db;
    const auto cfg = testConfig();
    ok(db.init("/patch-strings", cfg, std::make_unique<HostStorage>(path)), "init patch strings");
    auto items = db.createModel("Items");
    ok(items, "create Items");
    for (const char *id : {"direct", "batch-one", "batch-two"}) {
        JsonDocument doc;
        doc["_id"] = id;
        ok(items.model.create(doc), "create patch target");
    }

    struct Text {
        char label[32] = "original label";
        char tag[32] = "original tag";
        char key[32] = "original key";
    };
    const auto patchWith = [](JsonDocument &patch, const Text &text) {
        patch["label"] = text.label;
        JsonObject nested = patch["nested"].to<JsonObject>();
        nested[ArduinoJson::JsonString(text.key, true)].to<JsonArray>().add(text.tag);
    };
    const auto verify = [](FreshModel model) {
        for (const char *id : {"direct", "batch-one", "batch-two"}) {
            const FreshResult found = model.findById(id);
            ok(found, "read patched record");
            check(found.doc["label"] == "original label", "patch retained borrowed scalar");
            check(found.doc["nested"]["original key"][0] == "original tag",
                  "patch retained borrowed nested key or value");
        }
    };

    {
        Text directText;
        JsonDocument directPatch;
        patchWith(directPatch, directText);
        ok(items.model.updateById("direct", directPatch), "patch by ID");

        Text batchText;
        JsonDocument batchPatch;
        patchWith(batchPatch, batchText);
        const auto batch = items.model.update([](const JsonDocument &record) {
            return record["_id"] != "direct";
        }, batchPatch);
        ok(batch, "patch by predicate");
        check(batch.affectedCount == 2, "wrong batch update count");

        for (Text *text : {&directText, &batchText}) {
            std::strcpy(text->label, "reused label");
            std::strcpy(text->tag, "reused tag");
            std::strcpy(text->key, "reused key");
        }
        verify(items.model);
    }

    ok(db.flush(), "persist detached patches");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close patch strings");
    ok(db.init("/patch-strings", cfg, std::make_unique<HostStorage>(path)), "reopen patch strings");
    verify(db.model("Items"));
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close patched records");
}

void testOverflowedUpdatePatch(const std::string &path) {
    Fresh db;
    const auto cfg = testConfig();
    ok(db.init("/overflowed-patch", cfg, std::make_unique<HostStorage>(path)), "init overflow test");
    auto items = db.createModel("Items");
    ok(items, "create Items");
    JsonDocument original;
    original["_id"] = "device";
    JsonArray originalIds = original["identities"].to<JsonArray>();
    originalIds.add("first");
    originalIds.add("second");
    ok(items.model.create(original), "create device");

    JsonDocument patch(&FreshJsonAllocator());
    JsonArray identities = patch["identities"].to<JsonArray>();
    check(identities.add("first"), "add first identity");
    FreshTestConfigureAllocationFailure(1, FreshAllocationCategory::JsonDocument);
    const bool added = identities.add(std::string("second"));
    FreshTestResetAllocationFailure();
    check(!added && patch.overflowed(), "patch construction should have failed");

    const auto direct = items.model.updateById("device", patch);
    const auto batch = items.model.update([](const JsonDocument &) { return true; }, patch);
    check(!direct && direct.status == FreshStatus::OutOfMemory, "direct update accepted partial patch");
    check(!batch && batch.status == FreshStatus::OutOfMemory, "batch update accepted partial patch");
    const auto verify = [](FreshModel model) {
        const auto device = model.findById("device");
        ok(device, "read device");
        const auto ids = device.doc["identities"].as<JsonArrayConst>();
        check(ids.size() == 2 && ids[0] == "first" && ids[1] == "second",
              "partial patch replaced stored identities");
    };
    verify(items.model);
    ok(db.flush(), "flush device");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close overflow test");
    ok(db.init("/overflowed-patch", cfg, std::make_unique<HostStorage>(path)), "reopen device");
    verify(db.model("Items"));
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close reopened device");
}

void testOversizeAtomicity(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    cfg.maxDocumentBytes = 256;
    cfg.maxJournalRecordBytes = 257;
    ok(db.init("/limits", cfg, std::make_unique<HostStorage>(path)), "init limited");
    auto items = db.createModel("Items");
    ok(items, "create limited model");
    JsonDocument small;
    small["_id"] = "safe";
    small["value"] = 1;
    ok(items.model.create(small), "create safe document");

    JsonDocument huge;
    huge["_id"] = "too-large";
    huge["payload"] = std::string(180, 'x');
    auto reject = items.model.create(huge);
    check(!reject && reject.status == FreshStatus::SizeLimitExceeded,
          "oversize create succeeded");
    JsonDocument hugePatch;
    hugePatch["payload"] = std::string(180, 'x');
    reject = items.model.updateById("safe", hugePatch);
    check(!reject && reject.status == FreshStatus::SizeLimitExceeded,
          "oversize update succeeded");
    reject = items.model.update([](const JsonDocument &) { return true; }, hugePatch);
    check(!reject && reject.status == FreshStatus::SizeLimitExceeded,
          "oversize batch succeeded");
    auto surviving = items.model.findById("safe");
    ok(surviving, "read unaffected document");
    check((surviving.doc["value"] | 0) == 1 && surviving.doc["payload"].isNull(),
          "failed preflight modified RAM");
    ok(db.forceSync(), "sync valid record");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close limits");

    Fresh restored;
    ok(restored.init("/limits", cfg, std::make_unique<HostStorage>(path)), "reload limits");
    auto persisted = restored.model("Items").findById("safe");
    ok(persisted, "find safe record");
    check((persisted.doc["value"] | 0) == 1 && persisted.doc["payload"].isNull(),
          "failed preflight persisted");
    auto missing = restored.model("Items").findById("too-large");
    check(!missing && missing.status == FreshStatus::DocumentNotFound,
          "rejected record persisted");
    ok(restored.deinit(FreshDeinitOptions{.sync = false}), "close restored limits");
}

void testSharedRecordLifetime() {
    JsonDocument document;
    document["value"] = 42;
    FreshDocument record;
    ok(record.assign(std::move(document), Strata::Placement::PreferExternal),
       "allocate shared record");

    const auto copyAndRead = [](FreshDocument source) {
        for (size_t i = 0; i < 1000; ++i) {
            FreshDocument copy = source;
            FreshDocument moved = std::move(copy);
            copy = moved;
            check(((*copy)["value"] | 0) == 42, "shared record changed during copy or release");
        }
    };
    auto first = std::async(std::launch::async, copyAndRead, record);
    auto second = std::async(std::launch::async, copyAndRead, record);
    record = FreshDocument{};
    first.get();
    second.get();
}

void testRecordAllocationFailure(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    ok(db.init("/record-memory", cfg, std::make_unique<HostStorage>(path)), "init record memory");
    auto items = db.createModel("Items");
    ok(items, "create Items");
    const auto create = [&](const char *id) {
        JsonDocument document;
        document["_id"] = id;
        document["value"] = 1;
        ok(items.model.create(document), "create record");
    };
    Strata::lastContainerPlacement = Strata::Placement::Default;
    create("first");
    check(Strata::lastContainerPlacement == Strata::Placement::PreferExternal,
          "live record index did not prefer external memory");
    create("second");

    JsonDocument patch;
    patch["value"] = 2;
    FreshTestConfigureAllocationFailure(2, FreshAllocationCategory::Record);
    const auto rejected = items.model.update([](const JsonDocument &) { return true; }, patch);
    FreshTestResetAllocationFailure();
    check(!rejected && rejected.status == FreshStatus::OutOfMemory, "batch ignored record allocation failure");
    for (const char *id : {"first", "second"}) {
        const auto unchanged = items.model.findById(id);
        ok(unchanged, "read existing record");
        check((unchanged.doc["value"] | 0) == 1, "failed batch published a replacement");
    }

    ok(db.forceSync(), "persist two snapshot records");
    create("journal");
    ok(db.flush(), "persist journal record after snapshot");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close record memory fixture");

    for (const size_t failOnCall : {1u, 3u}) {
        FreshTestConfigureAllocationFailure(failOnCall, FreshAllocationCategory::Record);
        const auto failed = db.init("/record-memory", cfg, std::make_unique<HostStorage>(path));
        const auto matchingCalls = FreshTestMatchingAllocationCount();
        FreshTestResetAllocationFailure();
        check(!failed && matchingCalls == failOnCall, "reopen ignored record allocation failure");
        const auto diagnostics = db.diagnostics();
        check(diagnostics.modelLoads.size() == 1, "reopen lost model diagnostics");
        const auto &info = diagnostics.modelLoads.front();
        const auto status = failOnCall == 1 ? info.snapshotStatus : info.journalStatus;
        check(status == FreshStatus::OutOfMemory && info.status == FreshLoadStatus::FailedToLoad,
              "reopen treated record allocation failure as recoverable corruption");
    }

    cfg.memory.allocation = Strata::Placement::Internal;
    Strata::lastContainerPlacement = Strata::Placement::Default;
    ok(db.init("/record-memory", cfg, std::make_unique<HostStorage>(path)), "retry record memory");
    check(Strata::lastContainerPlacement == Strata::Placement::Internal,
          "reopened record index did not use the configured allocation policy");
    for (const char *id : {"first", "second", "journal"}) {
        const auto restored = db.model("Items").findById(id);
        ok(restored, "read restored record");
        check((restored.doc["value"] | 0) == 1, "retry lost a persisted record or published the failed batch");
    }
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close retried record memory fixture");
}

void testFailedInitDiagnostics(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    cfg.syncIntervalMS = 50;
    ok(db.init("/diagnostics", cfg, std::make_unique<HostStorage>(path)), "init diagnostics");
    auto items = db.createModel("Items");
    auto other = db.createModel("Other");
    ok(items, "create Items");
    ok(other, "create Other");
    // Establish the manifest and empty snapshots first. A forced sync after
    // inserting the record would checkpoint it and remove the journal.
    ok(db.forceSync(), "persist diagnostics models");
    const auto before = db.diagnostics().syncSuccesses;
    JsonDocument doc;
    doc["_id"] = "persisted";
    doc["value"] = 42;
    ok(items.model.create(doc), "create persisted record");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline &&
           db.diagnostics().syncSuccesses <= before) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(db.diagnostics().syncSuccesses > before, "diagnostics journal was not synced");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close diagnostics fixture");
    size_t nonemptyJournals = 0;
    for (const auto &entry : std::filesystem::directory_iterator(
             std::filesystem::path(path) / "diagnostics" / "models")) {
        const auto journal = entry.path() / FreshJournalFile;
        if (std::filesystem::is_regular_file(journal) && std::filesystem::file_size(journal) > 0) {
            ++nonemptyJournals;
        }
    }
    check(nonemptyJournals == 1, "expected exactly one persisted journal for fault injection");

    FreshTestConfigureAllocationFailure(1, FreshAllocationCategory::JournalPayload);
    const auto failed = db.init("/diagnostics", cfg, std::make_unique<HostStorage>(path));
    const auto matchingCalls = FreshTestMatchingAllocationCount();
    FreshTestResetAllocationFailure();
    check(matchingCalls == 1, "journal allocation fault was not reached");
    check(!failed && failed.status == FreshStatus::OutOfMemory,
          "journal allocation failure did not fail init");
    check(failed.message.find("Items") != std::string::npos &&
          failed.message.find("journal [out of memory]") != std::string::npos,
          "init error lost model name or underlying journal status");
    const auto diagnostics = db.diagnostics();
    check(diagnostics.modelLoads.size() == 2 && diagnostics.degradedModelCount == 1,
          "failed init lost per-model diagnostics");
    std::string storageId;
    for (const auto &info : diagnostics.modelLoads) {
        if (info.modelName == "Items") {
            check(info.status == FreshLoadStatus::FailedToLoad && info.degraded &&
                  info.snapshotStatus == FreshStatus::Ok &&
                  info.journalStatus == FreshStatus::OutOfMemory &&
                  !info.journalMessage.empty() && !info.storageId.empty(),
                  "journal allocation failure details missing");
            check(failed.message.find(info.storageId) != std::string::npos &&
                  failed.message.find(info.journalMessage) != std::string::npos,
                  "init message lost storage ID or original error");
            storageId = info.storageId;
        } else {
            check(info.modelName == "Other" && !info.degraded,
                  "healthy model diagnostics lost");
        }
    }
    check(!storageId.empty(), "missing failed model diagnostic");

    // A retry on the same instance must reset stale diagnostics and load data.
    ok(db.init("/diagnostics", cfg, std::make_unique<HostStorage>(path)), "retry diagnostics");
    const auto retried = db.diagnostics();
    check(retried.modelLoads.size() == 2 && retried.degradedModelCount == 0,
          "retry retained stale diagnostics");
    auto persisted = db.model("Items").findById("persisted");
    ok(persisted, "read persisted record after retry");
    check((persisted.doc["value"] | 0) == 42, "failed init changed data");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close retry");

    // A corrupt snapshot with no journal is also fatal. Create the fixture
    // directly to avoid depending on the snapshot scheduling policy.
    const auto modelPath = std::filesystem::path(path) / "diagnostics" / "models" / storageId;
    std::filesystem::remove(modelPath / FreshJournalFile);
    std::filesystem::remove(modelPath / "snapshot.a.msgpack");
    std::filesystem::remove(modelPath / "snapshot.b.msgpack");
    {
        std::ofstream corrupt(modelPath / "snapshot.a.msgpack", std::ios::binary);
        corrupt << "invalid snapshot";
        check(static_cast<bool>(corrupt), "could not create corrupt snapshot fixture");
    }
    const auto corrupt = db.init("/diagnostics", cfg, std::make_unique<HostStorage>(path));
    check(!corrupt && corrupt.message.find("snapshot [corrupt data]") != std::string::npos &&
          corrupt.message.find("journal not found") != std::string::npos,
          "corrupt snapshot init error missing stage details");
    const auto corruptDiagnostics = db.diagnostics();
    check(corruptDiagnostics.degradedModelCount == 1, "corrupt snapshot diagnostic missing");
    for (const auto &info : corruptDiagnostics.modelLoads) {
        if (info.modelName == "Items") {
            check(info.snapshotStatus == FreshStatus::CorruptData &&
                  info.journalStatus == FreshStatus::Ok &&
                  info.journalMessage == "journal not found" &&
                  info.status == FreshLoadStatus::FailedToLoad,
                  "corrupt snapshot and missing journal results not distinguished");
        }
    }
}

void testSequenceChecks() {
    FreshPendingRecord record;
    record.sequence = 1;
    record.preparedJournalBytes = 100;
    struct Boundary { uint64_t sequence; size_t bytes; };
    const Boundary boundaries[] = {
        {127, 100}, {128, 101}, {255, 101}, {256, 102},
        {65535, 102}, {65536, 104}, {4294967295ULL, 104},
        {4294967296ULL, 108}
    };
    for (const auto &boundary : boundaries) {
        ok(FreshCheckPreparedJournalSize(record, boundary.sequence, boundary.bytes),
           "valid sequence size");
        if (boundary.bytes > 100) {
            auto failure = FreshCheckPreparedJournalSize(
                record, boundary.sequence, boundary.bytes - 1);
            check(!failure && failure.status == FreshStatus::SizeLimitExceeded,
                  "sequence-width boundary bypassed size limit");
        }
    }
    record.preparedJournalBytes = 0;
    auto failure = FreshCheckPreparedJournalSize(record, 1, 100);
    check(!failure && failure.status == FreshStatus::InternalError,
          "invalid prepared metadata accepted");
    ok(FreshCheckJournalSequenceRange(UINT64_MAX - 1, 1), "last legal sequence");
    failure = FreshCheckJournalSequenceRange(UINT64_MAX - 1, 2);
    check(!failure && failure.status == FreshStatus::InternalError,
          "sequence overflow accepted");
}

void testBackgroundSync(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    cfg.syncIntervalMS = 50;
    ok(db.init("/background", cfg, std::make_unique<HostStorage>(path)), "init background");
    auto items = db.createModel("Items");
    ok(items, "create background model");
    JsonDocument doc;
    doc["_id"] = "async";
    doc["value"] = 42;
    const auto before = db.diagnostics().syncSuccesses;
    ok(items.model.create(doc), "async create");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline &&
           db.diagnostics().syncSuccesses <= before) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(db.diagnostics().syncSuccesses > before, "no background sync");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "background deinit");

    Fresh restored;
    ok(restored.init("/background", cfg, std::make_unique<HostStorage>(path)), "background reopen");
    auto persisted = restored.model("Items").findById("async");
    ok(persisted, "read background persisted record");
    check((persisted.doc["value"] | 0) == 42, "async mutation was not persisted");
    ok(restored.deinit(FreshDeinitOptions{.sync = false}), "background close");
}

void testBackgroundJournalPages(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    cfg.syncIntervalMS = 350;
    cfg.snapshotRecordThreshold = 32;
    ok(db.init("/journal-pages", cfg, std::make_unique<HostStorage>(path)), "init journal pages");
    auto first = db.createModel("First");
    auto second = db.createModel("Second");
    ok(first, "create First");
    ok(second, "create Second");
    ok(db.flush(), "publish model manifest");
    const auto before = db.diagnostics().syncSuccesses;

    const std::string payload(2600, 'x');
    for (unsigned index = 0; index < 36; ++index) {
        JsonDocument doc;
        const std::string id = "item-" + std::to_string(index);
        doc["_id"] = id;
        doc["value"] = payload;
        ok(first.model.create(doc), "enqueue First record");
    }
    JsonDocument trailing;
    trailing["_id"] = "other";
    ok(second.model.create(trailing), "enqueue Second record");

    // 32 KiB pages fit at most 12 of these records, plus a pass for Second.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline &&
           db.diagnostics().syncSuccesses < before + 4) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(db.diagnostics().syncSuccesses >= before + 4, "journal was not synced in pages");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close journal pages");

    Fresh restored;
    ok(restored.init("/journal-pages", cfg, std::make_unique<HostStorage>(path)), "reopen pages");
    for (unsigned index = 0; index < 36; ++index) {
        const std::string id = "item-" + std::to_string(index);
        ok(restored.model("First").findById(id.c_str()), "reload First record");
    }
    ok(restored.model("Second").findById("other"), "reload Second record");
    ok(restored.deinit(FreshDeinitOptions{.sync = false}), "close restored pages");
}

void createRecord(FreshModel &model, const std::string &id, size_t bytes = 0) {
    JsonDocument document;
    document["_id"] = id;
    document["payload"] = std::string(bytes, 'x');
    ok(model.create(document), id.c_str());
}

std::mutex checkpointMutex;
std::condition_variable checkpointCondition;
bool checkpointEntered = false;
bool checkpointReleased = false;

void pauseCheckpoint() {
    std::unique_lock lock(checkpointMutex);
    checkpointEntered = true;
    checkpointCondition.notify_all();
    checkpointCondition.wait_for(lock, std::chrono::seconds(10), [] {
        return checkpointReleased;
    });
}

void testCheckpointDoesNotBlockCreates(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    cfg.syncIntervalMS = 100;
    cfg.snapshotRecordThreshold = 1;
    ok(db.init("/checkpoint", cfg, std::make_unique<HostStorage>(path)), "init checkpoint");
    auto first = db.createModel("First");
    auto second = db.createModel("Second");
    ok(first, "create First");
    ok(second, "create Second");
    ok(db.flush(), "publish checkpoint baselines");

    FreshTestBeforeCheckpoint(pauseCheckpoint);
    createRecord(first.model, "checkpointed");
    {
        std::unique_lock lock(checkpointMutex);
        const bool reached = checkpointCondition.wait_for(lock, std::chrono::seconds(5), [] {
            return checkpointEntered;
        });
        if (!reached) {
            checkpointReleased = true;
            FreshTestBeforeCheckpoint(nullptr);
        }
        check(reached, "background checkpoint did not start");
    }
    auto created = std::async(std::launch::async, [&] {
        createRecord(second.model, "independent");
        createRecord(first.model, "after-cutoff");
    });
    const auto status = created.wait_for(std::chrono::seconds(2));
    {
        std::lock_guard lock(checkpointMutex);
        checkpointReleased = true;
    }
    checkpointCondition.notify_all();
    created.get();
    check(status == std::future_status::ready, "checkpoint blocked a concurrent create");
    ok(db.flush(), "sync records accepted during checkpoint");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close checkpoint");
    ok(db.init("/checkpoint", cfg, std::make_unique<HostStorage>(path)), "reopen checkpoint");
    ok(db.model("First").findById("checkpointed"), "read checkpointed record");
    ok(db.model("First").findById("after-cutoff"), "replay concurrent First record");
    ok(db.model("Second").findById("independent"), "replay independent Second record");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close restored checkpoint");
}

void testOversizedCheckpointKeepsJournalsMoving(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    cfg.maxDocumentBytes = 256;
    cfg.maxJournalRecordBytes = 512;
    cfg.maxSnapshotBytes = 512;
    ok(db.init("/large-checkpoint", cfg, std::make_unique<HostStorage>(path)), "init large checkpoint");
    auto large = db.createModel("Large");
    auto other = db.createModel("Other");
    ok(large, "create Large");
    ok(other, "create Other");
    ok(db.flush(), "publish large checkpoint baselines");
    for (int index = 0; index < 8; ++index) {
        createRecord(large.model, "large-" + std::to_string(index), 120);
    }
    createRecord(other.model, "other");
    const auto result = db.forceSync();
    check(!result && result.status == FreshStatus::SizeLimitExceeded, "oversized checkpoint did not fail");
    const auto failure = db.diagnostics().lastSyncFailure;
    check(failure.modelName == "Large" && failure.payload == FreshSyncPayload::Snapshot &&
          failure.actualBytes > cfg.maxSnapshotBytes && !failure.attemptedWrite,
          "oversized checkpoint diagnostics lost model or size");
    createRecord(large.model, "after-failure");
    ok(db.flush(), "drain journal after compaction failure");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close large checkpoint");
    ok(db.init("/large-checkpoint", cfg, std::make_unique<HostStorage>(path)), "reopen large checkpoint");
    for (int index = 0; index < 8; ++index) {
        ok(db.model("Large").findById("large-" + std::to_string(index)), "replay oversized model");
    }
    ok(db.model("Large").findById("after-failure"), "replay after failed checkpoint");
    ok(db.model("Other").findById("other"), "replay independent model after failed checkpoint");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close restored large checkpoint");
}

void testTornJournalIsRepairedBeforeAppend(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    ok(db.init("/torn-journal", cfg, std::make_unique<HostStorage>(path)), "init torn journal");
    auto first = db.createModel("First");
    auto other = db.createModel("Other");
    ok(first, "create First");
    ok(other, "create Other");
    ok(db.flush(), "publish torn journal baselines");
    createRecord(first.model, "durable-prefix");
    ok(db.flush(), "sync prefix before torn journal");
    createRecord(first.model, "before-torn-record");
    createRecord(first.model, "torn");
    createRecord(first.model, "after-torn-record");
    createRecord(other.model, "independent");
    FreshTestInjectPartialJournalWrite(2);
    auto result = db.flush();
    check(!result && result.status == FreshStatus::FileSystemError, "partial journal write was accepted");
    const auto failure = db.diagnostics().lastSyncFailure;
    check(failure.modelName == "First" && failure.stage == FreshSyncStage::JournalWrite &&
          failure.attemptedWrite, "partial journal failure could not be identified");
    createRecord(first.model, "captured-by-repair");
    ok(db.flush(), "repair journal with verified snapshot");
    createRecord(first.model, "after-repair");
    ok(db.flush(), "append after journal repair");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close repaired journal");
    ok(db.init("/torn-journal", cfg, std::make_unique<HostStorage>(path)), "reopen repaired journal");
    for (const char *id : {
             "durable-prefix", "before-torn-record", "torn", "after-torn-record",
             "captured-by-repair", "after-repair"
         }) {
        ok(db.model("First").findById(id), id);
    }
    ok(db.model("Other").findById("independent"), "replay independent model");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close restored journal");
}

void testJournalPageSync(const std::string &path) {
    Fresh db;
    FreshConfig cfg = testConfig();
    ok(db.init("/page-sync", cfg, std::make_unique<HostStorage>(path)), "init page sync");
    auto stream = db.createModel("Audit", FreshModelType::Stream);
    ok(stream, "create Audit");
    ok(db.flush(), "publish page sync baseline");

    const auto append = [&](unsigned ordinal) {
        JsonDocument entry;
        entry["ordinal"] = ordinal;
        ok(stream.model.append(entry), "append stream record");
    };
    for (unsigned ordinal = 1; ordinal <= 17; ++ordinal) append(ordinal);
    const auto syncsBefore = FreshTestJournalSyncCount();
    ok(db.flush(), "sync two journal pages");
    check(FreshTestJournalSyncCount() == syncsBefore + 2, "expected one sync per bounded page");

    append(18);
    append(19);
    FreshTestInjectJournalSyncFailure();
    const auto failed = db.flush();
    check(!failed && failed.status == FreshStatus::FileSystemError, "page sync failure was accepted");
    const auto failure = db.diagnostics().lastSyncFailure;
    check(failure.modelName == "Audit" && failure.stage == FreshSyncStage::JournalWrite &&
          failure.attemptedWrite, "failed page sync diagnostics lost context");
    check(FreshTestJournalSyncCount() == syncsBefore + 3, "expected one sync attempt on the failed page");

    append(20);
    ok(db.flush(), "repair page after ambiguous flush");
    append(21);
    ok(db.flush(), "append after failed page repair");
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close page sync fixture");
    ok(db.init("/page-sync", cfg, std::make_unique<HostStorage>(path)), "reopen page sync fixture");
    const auto recovered = db.model("Audit").retrieve();
    ok(recovered, "retrieve recovered stream");
    check(recovered.affectedCount == 21, "page repair lost or duplicated stream records");
    const auto entries = recovered.doc.as<JsonArrayConst>();
    for (size_t index = 0; index < entries.size(); ++index) {
        check(entries[index]["ordinal"] == index + 1, "expected each stream record in order");
    }
    ok(db.deinit(FreshDeinitOptions{.sync = false}), "close recovered page sync fixture");
}

#include "quarantine_cases.h"
#include "journal_crash_cases.h"
#include "segment_crash_cases.h"
} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::cerr << "Usage: fresh-journal-host <temporary-directory>\n";
        return 2;
    }
    try {
        const std::filesystem::path root(argv[1]);
        testSequenceChecks();
        testSharedRecordLifetime();
        testRecordAllocationFailure((root / "record-memory").string());
        testMutations((root / "mutations").string());
        testUpdatePatchStringOwnership((root / "patch-strings").string());
        testOverflowedUpdatePatch((root / "overflowed-patch").string());
        testOversizeAtomicity((root / "limits").string());
        testBackgroundSync((root / "background").string());
        testBackgroundJournalPages((root / "journal-pages").string());
        testCheckpointDoesNotBlockCreates((root / "checkpoint").string());
        testOversizedCheckpointKeepsJournalsMoving((root / "large-checkpoint").string());
        testTornJournalIsRepairedBeforeAppend((root / "torn-journal").string());
        testJournalPageSync((root / "page-sync").string());
        testFailedInitDiagnostics((root / "diagnostics").string());
        testQuarantineCases((root / "quarantine").string());
        testUnreadableJournal((root / "unreadable-journal").string());
        testUnreadableDurableSlotFallback((root / "slot-fallback").string());
        testQuarantineDiscardCleanup((root / "quarantine-cleanup").string());
        testProtectedQuarantineRestore((root / "log-restore").string());
        testJournalCrashCases((root / "journal-crash").string());
        testSegmentCrashCases((root / "segments").string());
        std::cout << "Fresh journal preflight host regression: PASS\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "Fresh journal preflight host regression: FAIL: "
                  << error.what() << '\n';
        return 1;
    }
}
