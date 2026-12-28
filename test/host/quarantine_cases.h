#pragma once

inline void testUnreadableJournal(const std::string &path) {
    namespace fs = std::filesystem;
    struct FaultFile : FreshFileBackend {
        explicit FaultFile(std::unique_ptr<FreshFileBackend> file) : file(std::move(file)) {}
        bool isOpen() const override { return file->isOpen(); }
        int available() override { return file->available(); }
        int read() override { return file->read(); }
        int read(uint8_t *buffer, size_t size) override {
            if (file->position() == 0) return file->read(buffer, size);
            readFailed = true;
            return -1;
        }
        int peek() override { return file->peek(); }
        size_t write(uint8_t byte) override { return file->write(byte); }
        size_t write(const uint8_t *buffer, size_t size) override { return file->write(buffer, size); }
        bool seek(size_t position) override { return file->seek(position); }
        size_t position() const override { return file->position(); }
        size_t size() const override { return file->size(); }
        FreshResult sync() override { return file->sync(); }
        FreshResult close() override { return file->close(); }
        int error() const override { return readFailed ? EIO : file->error(); }
        std::unique_ptr<FreshFileBackend> file;
        bool readFailed = false;
    };
    struct FaultStorage : HostStorage {
        FaultStorage(const std::string &path, std::string journal, size_t &failures)
            : HostStorage(path), journal(std::move(journal)), failures(failures) {}
        FreshResult openBackend(const char *logicalPath, FreshOpenMode mode,
                                std::unique_ptr<FreshFileBackend> &backend) override {
            FreshResult result = HostStorage::openBackend(logicalPath, mode, backend);
            if (result && mode == FreshOpenMode::Read && logicalPath == journal && failures > 0) {
                --failures;
                backend = std::make_unique<FaultFile>(std::move(backend));
            }
            return result;
        }
        std::string journal;
        size_t &failures;
    };

    Fresh db;
    auto config = testConfig();
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "init journal fault fixture");
    auto affected = db.createModel("Affected");
    auto healthy = db.createModel("Healthy");
    ok(affected, "create affected model");
    ok(healthy, "create healthy model");
    ok(db.flush(), "persist initial snapshots");
    createRecord(affected.model, "committed");
    ok(db.flush(), "persist committed journal record");
    ok(db.deinit({.sync = false}), "close journal fault fixture");

    std::string journal;
    for (const auto &entry : fs::directory_iterator(fs::path(path) / "db/models")) {
        const auto candidate = entry.path() / FreshJournalFile;
        if (fs::exists(candidate) && fs::file_size(candidate) > 0)
            journal = "/" + fs::relative(candidate, path).string();
    }
    check(!journal.empty(), "expected a committed journal");
    size_t failures = 1;
    auto open = [&] { return db.init("/db", config, std::make_unique<FaultStorage>(path, journal, failures)); };
    config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModels;
    check(open().status == FreshStatus::FileSystemError && failures == 0, "existing policy changed");
    config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModelsAndUnreadableJournals;
    failures = 1;
    ok(open(), "retry transient journal failure");
    ok(db.model("Affected").findById("committed"), "retry must replay committed record");
    ok(db.deinit({.sync = false}), "close after transient failure");

    failures = 2;
    ok(open(), "quarantine persistent journal failure");
    check(failures == 0 && !db.model("Affected") && !db.createModel("Affected"),
          "unreadable journal must keep its model reserved");
    bool quarantined = false;
    for (const auto &info : db.diagnostics().modelLoads)
        if (info.modelName == "Affected")
            quarantined = info.status == FreshLoadStatus::Quarantined &&
                info.snapshotStatus == FreshStatus::Ok && info.journalStatus == FreshStatus::FileSystemError &&
                info.journalMessage.find("record header read failed") != std::string::npos &&
                info.journalMessage.find("errno=" + std::to_string(EIO)) != std::string::npos;
    check(quarantined, "missing journal I/O diagnosis");
    auto survivingModel = db.model("Healthy");
    createRecord(survivingModel, "healthy-write");
    ok(db.forceSync(), "persist unaffected model");
    ok(db.deinit({.sync = false}), "close with quarantine");
    ok(open(), "reopen when journal is readable");
    ok(db.model("Affected").findById("committed"), "quarantine lost a committed record");
    ok(db.model("Healthy").findById("healthy-write"), "quarantine lost an unrelated write");
    ok(db.deinit({.sync = false}), "close recovered database");
}

inline std::vector<uint8_t> captureSelectedBackup(Fresh &db, const FreshBackupOptions &selected) {
    FreshBackupEstimate estimate;
    ok(db.estimateBackup(selected, estimate), "estimate healthy backup");
    ok(db.startBackup(selected), "start healthy backup");
    std::vector<uint8_t> bytes(estimate.totalBytes);
    size_t count = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        count += db.readBackup(bytes.data() + count, bytes.size() - count, 50);
        auto state = db.backupStatus().state;
        if (count == bytes.size() && state == FreshBackupState::Finished) break;
        check(state != FreshBackupState::Error, "selective backup failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(count == bytes.size() && db.backupStatus().state == FreshBackupState::Finished,
          "incomplete selective backup");
    return bytes;
}

inline void testQuarantineCases(const std::string &path) {
    namespace fs = std::filesystem;
    Fresh db;
    auto config = testConfig();
    check(config.recoveryPolicy == FreshRecoveryPolicy::Strict, "recovery must default to strict");
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "quarantine fixture");
    auto bad = db.createModel("Lost");
    auto good = db.createModel("Healthy");
    ok(bad, "create damaged model");
    ok(good, "create healthy model");
    createRecord(bad.model, "original");
    createRecord(good.model, "survivor");
    ok(db.forceSync(), "persist quarantine fixture");
    ok(db.deinit({.sync = false}), "close quarantine fixture");

    const auto root = fs::path(path) / "db";
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "reopen quarantine fixture");
    auto stale = db.model("Lost");
    std::string id;
    for (const auto &info : db.diagnostics().modelLoads) {
        if (info.modelName == "Lost") id = info.storageId;
    }
    check(!id.empty() && stale, "missing original model");
    ok(db.deinit({.sync = false}), "close before damage");

    const auto damaged = root / "models" / id;
    const auto snapshot = damaged / "snapshot.a.msgpack";
    const std::string raw = std::string(1024, '\0') + "corrupt";
    fs::remove(damaged / "snapshot.b.msgpack");
    fs::remove(damaged / FreshJournalFile);
    std::ofstream(snapshot, std::ios::binary) << raw;
    const auto orphan = root / "models" / "0123456789abcdef";
    fs::create_directory(orphan);
    std::ofstream(orphan / "future.format") << "unknown";
    const auto strict = db.init("/db", config, std::make_unique<HostStorage>(path));
    check(!strict && strict.status == FreshStatus::CorruptData, "strict startup accepted damaged snapshot");

    class Sink : public Print {
      public:
        std::string bytes;
        size_t limit = SIZE_MAX;
        size_t write(uint8_t byte) override {
            if (bytes.size() == limit) return 0;
            bytes.push_back(static_cast<char>(byte));
            return 1;
        }
    };
    FreshRecovery recovery(root.string());
    FreshRecoveryListing listing;
    ok(recovery.inspect("", listing), "inspect failed database");
    check(!listing.entries.empty(), "missing raw artifacts");
    const auto relative = "models/" + id;
    ok(recovery.inspect(relative, listing), "inspect damaged directory");
    const auto artifact = relative + "/snapshot.a.msgpack";
    bool listed = false;
    for (const auto &entry : listing.entries) {
        if (entry.path == artifact && !entry.isDirectory && entry.size == raw.size()) listed = true;
    }
    check(listed, "missing damaged snapshot");
    Sink out;
    auto copied = recovery.exportArtifact(artifact, out);
    check(copied && copied.affectedCount == raw.size() && out.bytes == raw, "lossy recovery export");
    Sink partial;
    partial.limit = 513;
    copied = recovery.exportArtifact(artifact, partial);
    check(!copied && copied.affectedCount == partial.limit, "short output reported success");
    Sink unknown;
    ok(recovery.exportArtifact("models/0123456789abcdef/future.format", unknown), "unknown format");
    check(unknown.bytes == "unknown", "unknown artifact changed");
    fs::create_symlink(snapshot, root / "linked");
    fs::create_directory_symlink(damaged, root / "linked-dir");
    ok(recovery.inspect("", listing), "inspect with unsafe entries");
    check(listing.skippedEntries == 2, "unsafe entries not reported");
    for (const std::string &unsafe : std::vector<std::string>{
             "", "/etc/passwd", "../db/" + artifact, "models//" + id, "models/./" + id,
             "linked", "linked-dir/snapshot.a.msgpack", artifact + '\0' + "suffix", "models", "a\\b"}) {
        Sink rejected;
        check(!recovery.exportArtifact(unsafe, rejected) && rejected.bytes.empty(), "unsafe export");
    }
    fs::remove(root / "linked");
    fs::remove(root / "linked-dir");
    check(!recovery.inspect("missing", listing) && !fs::exists(root / "missing"),
          "inspection created a directory");
    check(!FreshRecovery((root / "missing").string()).inspect("", listing) &&
          !fs::exists(root / "missing"), "recovery created a database root");

    config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModels;
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "open with quarantine");
    const auto diagnostics = db.diagnostics();
    check(diagnostics.degradedModelCount == 1 && !diagnostics.garbageCollection.attempted &&
          fs::exists(orphan / "future.format"), "degraded startup ran garbage collection");
    bool quarantined = false;
    for (const auto &info : diagnostics.modelLoads) {
        if (info.modelName == "Lost" && info.storageId == id && info.degraded &&
            info.status == FreshLoadStatus::Quarantined && info.snapshotStatus == FreshStatus::CorruptData) {
            quarantined = true;
        }
    }
    check(quarantined, "missing quarantine diagnosis");
    const auto visible = db.listModels();
    check(visible && visible.models.size() == 1 && visible.models.front().name == "Healthy",
          "quarantined model appeared as empty");
    check(!stale && !stale.deleteById("original") && !db.model("Lost") && !db.createModel("Lost") &&
          !db.createModel("Lost", FreshModelType::Stream), "quarantine handle escape");
    check(!db.dropModel("Lost") && !db.dropModels({"Healthy", "Lost"}) && !db.dropAllModels() &&
          !db.renameModel("Lost", "Lost") && !db.renameModel("Lost", "New") &&
          !db.renameModel("Healthy", "Lost"), "quarantine schema escape");
    auto healthy = db.model("Healthy");
    ok(healthy.findById("survivor"), "healthy model inaccessible");
    createRecord(healthy, "after");
    ok(db.createModel("Added"), "create healthy model");
    ok(db.forceSync(), "sync while quarantined");

    FreshBackupEstimate estimate;
    FreshBackupOptions affected{{"Lost"}};
    check(!db.estimateBackup({}, estimate) && !db.startBackup() &&
          !db.estimateBackup(affected, estimate) && !db.startBackup(affected), "unsafe backup allowed");
    FreshBackupOptions selected{{"Healthy"}};
    ok(db.estimateBackup(selected, estimate), "estimate selective backup");
    check(estimate.modelCount == 1 && estimate.recordCount == 2, "wrong selective backup estimate");
    const auto bytes = captureSelectedBackup(db, selected);
    FreshBackupMetadata metadata;
    ok(db.inspectBackup(bytes.data(), bytes.size(), metadata), "inspect healthy backup");
    check(metadata.models.size() == 1 && metadata.models.front().name == "Healthy" &&
          metadata.recordCount == 2, "unexpected healthy backup contents");
    for (auto mode : {FreshRestoreMode::ReplaceSelected, FreshRestoreMode::ReplaceAll}) {
        FreshRestoreOptions options;
        options.mode = mode;
        check(db.backupImport(bytes.data(), bytes.size(), options).status == FreshStatus::CorruptData &&
              db.restoreBackup(bytes.data(), bytes.size(), options).status == FreshStatus::CorruptData,
              "restore accepted during quarantine");
    }
    ok(db.deinit(), "close quarantined database");
    Sink unchanged;
    ok(recovery.exportArtifact(artifact, unchanged), "read after sync");
    check(unchanged.bytes == raw && !fs::exists(damaged / "snapshot.b.msgpack") &&
          !fs::exists(damaged / FreshJournalFile), "quarantine modified damaged data");
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "reopen after degraded sync");
    check(!db.createModel("Lost") && db.model("Added") && db.model("Healthy").findById("after"),
          "manifest lost quarantine or healthy changes");
    check(!db.discardQuarantinedModel("Healthy") && !db.discardQuarantinedModel("Missing"),
          "discard accepted a healthy or missing model");
    ok(db.discardQuarantinedModel("Lost"), "stage explicit discard");
    check(!db.createModel("Lost"), "name reused before publication");
    ok(db.deinit({.sync = false}), "interrupt before discard publication");
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "reopen interrupted discard");
    ok(db.discardQuarantinedModel("Lost"), "retry explicit discard");
    ok(db.forceSync(), "publish discard");
    for (const auto &info : db.diagnostics().modelLoads)
        check(info.modelName != "Lost", "discard left stale quarantine diagnostics");
    check(db.createModel("Lost").result && db.model("Healthy").findById("after"),
          "discard failed to release name or damaged healthy model");
    ok(db.forceSync(), "publish replacement");
    ok(db.deinit(), "close replacement");
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "reopen replacement");
    check(db.model("Lost") && db.model("Healthy").findById("after"), "discard did not survive reboot");
    ok(db.deinit({.sync = false}), "close quarantine test");
}

inline void testQuarantineDiscardCleanup(const std::string &path) {
    namespace fs = std::filesystem;
    const auto findStorageId = [](const Fresh &db, const char *name) -> std::string {
        for (const auto &load : db.diagnostics().modelLoads) {
            if (load.modelName == name) return load.storageId;
        }
        return {};
    };

    // 1. Recursive removal clears unexpected files and subdirectories inside a
    //    quarantined model directory.
    {
        const std::string root = (fs::path(path) / "stray-files").string();
        Fresh db;
        auto config = testConfig();
        config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModels;
        ok(db.init("/db", config, std::make_unique<HostStorage>(root)), "init stray-files fixture");
        ok(db.createModel("LogRecentV1_0", FreshModelType::Stream), "create log model");
        auto healthy = db.createModel("Healthy");
        ok(healthy, "create healthy model");
        createRecord(healthy.model, "keep");
        ok(db.forceSync(), "persist stray-files fixture");
        ok(db.deinit({.sync = false}), "close stray-files fixture");

        ok(db.init("/db", config, std::make_unique<HostStorage>(root)), "reopen to read storage id");
        const std::string logId = findStorageId(db, "LogRecentV1_0");
        check(!logId.empty(), "missing LogRecentV1_0 storage id");
        ok(db.deinit({.sync = false}), "close before injecting stray files");

        const fs::path modelDir = fs::path(root) / "db" / "models" / logId;
        fs::remove(modelDir / "snapshot.a.msgpack");
        fs::remove(modelDir / "snapshot.b.msgpack");
        std::ofstream(modelDir / "stray.tmp", std::ios::binary) << "leftover";
        fs::create_directories(modelDir / "extra");
        std::ofstream(modelDir / "extra" / "nested.bin", std::ios::binary) << "nested";

        ok(db.init("/db", config, std::make_unique<HostStorage>(root)), "reopen quarantined stray-files");
        // Verify VFS backend surfaces errno when removing a non-empty directory directly.
        {
            const fs::path nonEmpty = fs::path(root) / "nonempty";
            fs::create_directories(nonEmpty);
            std::ofstream(nonEmpty / "child.bin", std::ios::binary) << "data";
            const FreshResult directRmdir = db.storage().removeDirectory("/nonempty");
            check(!directRmdir && directRmdir.status == FreshStatus::FileSystemError &&
                  directRmdir.message.find("errno=") != std::string::npos,
                  "expected errno detail from removeDirectoryBackend: " + directRmdir.message);
            fs::remove_all(nonEmpty);
        }
        bool quarantined = false;
        for (const auto &load : db.diagnostics().modelLoads) {
            if (load.modelName == "LogRecentV1_0" && load.status == FreshLoadStatus::Quarantined &&
                load.message == "snapshot not found") {
                quarantined = true;
            }
        }
        check(quarantined, "expected LogRecentV1_0 quarantined with snapshot not found");
        ok(db.discardQuarantinedModel("LogRecentV1_0"), "stage discard with stray files");
        ok(db.forceSync(), "forceSync should recursively remove stray files and subdirs");
        check(!fs::exists(modelDir), "quarantined model directory was not removed");
        check(db.diagnostics().degradedModelCount == 0, "degradedModelCount not cleared");
        for (const auto &load : db.diagnostics().modelLoads) {
            check(load.modelName != "LogRecentV1_0", "stale quarantine diagnostic remained");
        }
        ok(db.createModel("LogRecentV1_0", FreshModelType::Stream), "recreate discarded log model");
        ok(db.model("Healthy").findById("keep"), "healthy model damaged");
        ok(db.forceSync(), "persist recreated log model");
        ok(db.deinit({.sync = false}), "close stray-files test");
    }

    // 2. If removing the old directory fails after both manifest slots are
    //    published, Fresh reports the exact cleanup error, releases the model
    //    name and quarantine diagnostic, and leaves the old dir for GC.
    {
        class FailingRmdirStorage final : public HostStorage {
          public:
            FailingRmdirStorage(const std::string &root, std::string blockedDir)
                : HostStorage(root), _blockedDir(std::move(blockedDir)) {}
          protected:
            FreshResult removeDirectoryBackend(const char *logicalPath) override {
                if (logicalPath != nullptr && _blockedDir == logicalPath) {
                    return FreshResult::failure(
                        FreshStatus::FileSystemError,
                        "failed to remove storage directory (errno=5: Input/output error)"
                    );
                }
                return HostStorage::removeDirectoryBackend(logicalPath);
            }
          private:
            std::string _blockedDir;
        };

        const std::string root = (fs::path(path) / "unremovable-dir").string();
        Fresh db;
        auto config = testConfig();
        config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModels;
        ok(db.init("/db", config, std::make_unique<HostStorage>(root)), "init unremovable fixture");
        ok(db.createModel("LogRecentV1_0", FreshModelType::Stream), "create log model");
        ok(db.forceSync(), "persist unremovable fixture");
        ok(db.deinit({.sync = false}), "close unremovable fixture");

        ok(db.init("/db", config, std::make_unique<HostStorage>(root)), "reopen to read storage id");
        const std::string oldId = findStorageId(db, "LogRecentV1_0");
        check(!oldId.empty(), "missing old LogRecentV1_0 storage id");
        ok(db.deinit({.sync = false}), "close before breaking snapshots");

        const fs::path oldDir = fs::path(root) / "db" / "models" / oldId;
        fs::remove(oldDir / "snapshot.a.msgpack");
        fs::remove(oldDir / "snapshot.b.msgpack");

        FreshSyncReport failedReport;
        bool sawFailure = false;
        db.onSyncDetailed([&](const FreshSyncReport &report) {
            if (report.status != FreshStatus::Ok) {
                sawFailure = true;
                failedReport = report;
            }
        });

        ok(db.init("/db", config,
                   std::make_unique<FailingRmdirStorage>(root, "/db/models/" + oldId)),
           "reopen with blocked rmdir");
        ok(db.discardQuarantinedModel("LogRecentV1_0"), "stage discard with blocked rmdir");
        const FreshResult syncResult = db.forceSync();
        check(!syncResult && syncResult.status == FreshStatus::FileSystemError,
              "expected forceSync to report cleanup failure");
        check(sawFailure && failedReport.stage == FreshSyncStage::Cleanup &&
              failedReport.modelName == "LogRecentV1_0" &&
              failedReport.message.find("errno=5") != std::string::npos,
              "expected cleanup error with errno detail, got: " + failedReport.message);
        check(db.diagnostics().degradedModelCount == 0,
              "quarantine count not cleared after manifest publication");
        for (const auto &load : db.diagnostics().modelLoads) {
            check(load.modelName != "LogRecentV1_0",
                  "quarantine diagnostic remained after manifest publication");
        }
        // Recreating immediately must succeed under a distinct storage ID.
        ok(db.createModel("LogRecentV1_0", FreshModelType::Stream),
           "failed to recreate model after manifest-published discard");
        ok(db.forceSync(), "subsequent sync must succeed without infinite cleanup loop");
        ok(db.deinit({.sync = false}), "close after recreation");

        // Reopen with normal storage: replacement loads cleanly and startup GC
        // reclaims the orphaned old directory.
        ok(db.init("/db", config, std::make_unique<HostStorage>(root)), "reopen for GC");
        check(db.model("LogRecentV1_0") && db.diagnostics().degradedModelCount == 0,
              "replacement model did not survive reboot");
        const std::string newId = findStorageId(db, "LogRecentV1_0");
        check(!newId.empty() && newId != oldId, "replacement reused orphaned storage ID");
        check(!fs::exists(oldDir) && db.diagnostics().garbageCollection.result.removedDirectories >= 1,
              "startup GC did not reclaim orphaned directory");
        ok(db.deinit({.sync = false}), "close unremovable-dir test");
    }
}

inline void testProtectedQuarantineRestore(const std::string &path) {
    namespace fs = std::filesystem;
    Fresh db;
    auto config = testConfig();
    config.recoveryPolicy = FreshRecoveryPolicy::QuarantineFailedModels;
    const auto open = [&] { ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "open log fixture"); };
    constexpr auto logName = "LogRecentV1_0";
    open();
    auto log = db.createModel(logName, FreshModelType::Stream);
    auto zones = db.createModel("Zones");
    ok(log, "create log");
    ok(zones, "create zones");
    createRecord(zones.model, "archived");
    // Exercise staging a full configuration alongside the old registry.
    FreshBackupOptions selection{{"Zones"}};
    for (size_t i = 0; i < 23; ++i) {
        const auto name = "Config" + std::to_string(i);
        auto model = db.createModel(name.c_str());
        ok(model, "create configuration model");
        selection.modelNames.push_back(name);
        for (size_t row = 0; row < (i < 12 ? 8u : 7u); ++row) {
            createRecord(model.model, "item" + std::to_string(row), 256);
        }
    }
    ok(db.forceSync(), "persist log baseline");
    JsonDocument message;
    message["event"] = "preserve this journal";
    ok(log.model.append(message), "append log");
    ok(db.flush(), "persist log journal");
    const auto selected = captureSelectedBackup(db, selection);
    FreshBackupMetadata metadata;
    ok(db.inspectBackup(selected.data(), selected.size(), metadata), "inspect selected backup");
    check(metadata.modelCount == 24 && metadata.recordCount == 174, "unexpected selected backup size");
    const auto collision = captureSelectedBackup(db, FreshBackupOptions{{"Zones", logName}});
    createRecord(zones.model, "local");
    ok(db.flush(), "persist later change");
    ok(db.deinit({.sync = false}), "close log fixture");
    open();
    std::string logId;
    const auto baseline = db.diagnostics();
    for (const auto &load : baseline.modelLoads) {
        if (load.modelName == logName) logId = load.storageId;
    }
    check(!logId.empty(), "missing log storage ID");
    ok(db.deinit({.sync = false}), "close before removing log snapshots");
    const auto dir = fs::path(path) / "db" / "models" / logId;
    fs::remove(dir / "snapshot.a.msgpack");
    fs::remove(dir / "snapshot.b.msgpack");
    const auto files = [&] {
        std::map<std::string, std::string> result;
        for (const auto &entry : fs::directory_iterator(dir)) {
            std::ifstream input(entry.path(), std::ios::binary);
            check(input.good(), "log artifact unreadable");
            result.emplace(entry.path().filename().string(), std::string(std::istreambuf_iterator<char>(input), {}));
        }
        return result;
    };
    const auto original = files();
    check(original.count(FreshJournalFile) && !original.at(FreshJournalFile).empty(), "missing test journal");
    const auto verify = [&] {
        check(files() == original && !db.model(logName), "log files changed or log became writable");
        const auto diagnostics = db.diagnostics();
        for (const auto &load : diagnostics.modelLoads) {
            if (load.modelName == logName && load.storageId == logId &&
                load.modelType == FreshModelType::Stream && load.status == FreshLoadStatus::Quarantined &&
                load.message == "snapshot not found") return;
        }
        throw std::runtime_error("quarantined log lost its registry entry");
    };
    open();
    verify();
    FreshRestoreOptions options;
    auto restore = [&] { return db.restoreBackup(selected.data(), selected.size(), options); };
    check(restore().status == FreshStatus::CorruptData, "unnamed quarantine allowed");
    options.protectedModels = {logName};
    options.mode = FreshRestoreMode::ReplaceAll;
    check(restore().status == FreshStatus::CorruptData, "full restore allowed");
    options.mode = FreshRestoreMode::ReplaceSelected;
    check(db.backupImport(selected.data(), selected.size(), options).status == FreshStatus::CorruptData,
          "RAM import allowed");
    check(db.restoreBackup(collision.data(), collision.size(), options).status == FreshStatus::InvalidArgument,
          "archive replaced a protected log");
    FreshTestConfigureRestoreFailure(FreshRestoreTestFailurePoint::BeforeManifestCommit);
    check(restore().status == FreshStatus::FileSystemError, "expected precommit failure");
    ok(db.deinit({.sync = false}), "close before retry");
    open();
    verify();
    ok(db.model("Zones").findById("local"), "failed restore changed existing data");
    ok(restore(), "selective restore with protected quarantine");
    verify();
    ok(db.deinit({.sync = false}), "close after restore");
    open();
    verify();
    ok(db.model("Zones").findById("archived"), "archive data missing after reopen");
    ok(db.model("Config22").findById("item6"), "configuration data missing after reopen");
    check(db.model("Zones").findById("local").status == FreshStatus::DocumentNotFound,
          "restore kept superseded local data");

    // A second missing snapshot must also be protected. Simulate a reset
    // after publishing the manifest but before switching the RAM registry.
    constexpr auto faultName = "LogFaultV1_1";
    ok(db.createModel(faultName, FreshModelType::Stream), "create fault log");
    auto currentZones = db.model("Zones");
    createRecord(currentZones, "later");
    ok(db.forceSync(), "persist second fixture");
    ok(db.deinit({.sync = false}), "close second fixture");
    open();
    std::string faultId;
    const auto second = db.diagnostics();
    for (const auto &load : second.modelLoads) {
        if (load.modelName == faultName) faultId = load.storageId;
    }
    check(!faultId.empty(), "missing fault log storage ID");
    ok(db.deinit({.sync = false}), "close before removing fault snapshots");
    const auto faultDir = fs::path(path) / "db" / "models" / faultId;
    fs::remove(faultDir / "snapshot.a.msgpack");
    fs::remove(faultDir / "snapshot.b.msgpack");
    open();
    check(restore().status == FreshStatus::CorruptData, "partial quarantine protection allowed");
    options.protectedModels.push_back(faultName);
    FreshTestConfigureRestoreFailure(FreshRestoreTestFailurePoint::AfterManifestCommit);
    check(restore().status == FreshStatus::FileSystemError, "expected postcommit reset");
    ok(db.deinit({.sync = false}), "simulate postcommit reset");
    open();
    verify();
    const auto reopened = db.diagnostics();
    bool faultPreserved = false;
    for (const auto &load : reopened.modelLoads) {
        if (load.modelName == faultName && load.storageId == faultId &&
            load.status == FreshLoadStatus::Quarantined) faultPreserved = true;
    }
    check(faultPreserved && !db.model(faultName), "lost a quarantine after postcommit reset");
    ok(db.model("Zones").findById("archived"), "postcommit reset lost archived data");
    check(db.model("Zones").findById("later").status == FreshStatus::DocumentNotFound,
          "postcommit reset lost committed restore");
    ok(db.deinit({.sync = false}), "close after verification");
}

inline void testUnreadableDurableSlotFallback(const std::string &path) {
    namespace fs = std::filesystem;
    struct FailingSlotFile final : FreshFileBackend {
        explicit FailingSlotFile(std::unique_ptr<FreshFileBackend> file, int err)
            : file(std::move(file)), err(err) {}
        bool isOpen() const override { return file->isOpen(); }
        int available() override { return file->available(); }
        int read() override {
            failed = true;
            return -1;
        }
        int read(uint8_t *, size_t) override {
            failed = true;
            return -1;
        }
        int peek() override { return file->peek(); }
        size_t write(uint8_t byte) override { return file->write(byte); }
        size_t write(const uint8_t *buffer, size_t size) override { return file->write(buffer, size); }
        bool seek(size_t position) override { return file->seek(position); }
        size_t position() const override { return file->position(); }
        size_t size() const override { return file->size(); }
        FreshResult sync() override { return file->sync(); }
        FreshResult close() override { return file->close(); }
        int error() const override { return failed ? err : file->error(); }
        std::unique_ptr<FreshFileBackend> file;
        int err;
        bool failed = false;
    };
    struct SlotFaultStorage final : HostStorage {
        SlotFaultStorage(const std::string &root, std::string target, size_t &failures, int err)
            : HostStorage(root), target(std::move(target)), failures(failures), err(err) {}
        FreshResult openBackend(const char *logicalPath, FreshOpenMode mode,
                                std::unique_ptr<FreshFileBackend> &backend) override {
            FreshResult result = HostStorage::openBackend(logicalPath, mode, backend);
            if (result && mode == FreshOpenMode::Read && logicalPath == target && failures > 0) {
                --failures;
                backend = std::make_unique<FailingSlotFile>(std::move(backend), err);
            }
            return result;
        }
        std::string target;
        size_t &failures;
        int err;
    };

    Fresh db;
    auto config = testConfig();
    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "init slot fallback fixture");
    auto model = db.createModel("Settings");
    ok(model, "create settings model");
    createRecord(model.model, "kept");
    ok(db.forceSync(), "persist mirrored manifest and snapshot slots");
    ok(db.deinit({.sync = false}), "close slot fallback fixture");

    ok(db.init("/db", config, std::make_unique<HostStorage>(path)), "reopen to inspect storage id");
    std::string storageId;
    for (const auto &load : db.diagnostics().modelLoads) {
        if (load.modelName == "Settings") storageId = load.storageId;
    }
    check(!storageId.empty(), "missing Settings storage id");
    ok(db.deinit({.sync = false}), "close after reading storage id");

    const std::string manifestA = "/db/manifest.a.msgpack";
    const std::string snapshotA = "/db/models/" + storageId + "/snapshot.a.msgpack";

    // 1. Transient FileSystemError on manifest slot A retries once and loads cleanly.
    size_t failures = 1;
    ok(db.init("/db", config, std::make_unique<SlotFaultStorage>(path, manifestA, failures, EBADMSG)),
       "retry transient manifest slot I/O error");
    check(failures == 0 && db.diagnostics().degradedModelCount == 0 && db.model("Settings").findById("kept"),
          "transient manifest slot retry did not preserve clean load");
    ok(db.deinit({.sync = false}), "close after transient manifest retry");

    // 2. Persistent FileSystemError on manifest slot A falls back to intact slot B.
    failures = 2;
    ok(db.init("/db", config, std::make_unique<SlotFaultStorage>(path, manifestA, failures, EBADMSG)),
       "fallback to manifest slot B on slot A I/O error");
    check(failures == 0 && db.model("Settings").findById("kept"),
          "manifest slot B fallback did not restore model");
    ok(db.deinit({.sync = false}), "close after manifest slot fallback");

    // 3. Persistent FileSystemError on snapshot slot A falls back to intact slot B
    //    and marks the model for snapshot healing.
    failures = 2;
    ok(db.init("/db", config, std::make_unique<SlotFaultStorage>(path, snapshotA, failures, EBADMSG)),
       "fallback to snapshot slot B on slot A I/O error");
    check(failures == 0 && db.model("Settings").findById("kept"),
          "snapshot slot B fallback did not restore document");
    bool recoveredSnapshot = false;
    for (const auto &load : db.diagnostics().modelLoads) {
        if (load.modelName == "Settings" && load.status == FreshLoadStatus::LoadedWithCorruptSnapshot) {
            recoveredSnapshot = true;
        }
    }
    check(recoveredSnapshot, "snapshot slot fallback did not report LoadedWithCorruptSnapshot");
    ok(db.forceSync(), "forceSync heals snapshot slots after slot fallback");
    ok(db.deinit({.sync = false}), "close after snapshot slot fallback");

    // 4. When slot A has FileSystemError and slot B is corrupt, report FileSystemError
    //    with errno detail rather than masking it as CorruptData.
    const fs::path snapshotBPath = fs::path(path) / "db" / "models" / storageId / "snapshot.b.msgpack";
    std::ofstream(snapshotBPath, std::ios::binary) << "corrupt";
    failures = 2;
    const FreshResult failed = db.init(
        "/db", config, std::make_unique<SlotFaultStorage>(path, snapshotA, failures, EIO)
    );
    check(!failed && failed.status == FreshStatus::FileSystemError &&
          failed.message.find("errno=" + std::to_string(EIO)) != std::string::npos,
          "expected FileSystemError with errno detail when neither slot is readable: " + failed.message);
}
