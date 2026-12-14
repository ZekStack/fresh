#pragma once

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
    ok(db.estimateBackup(selected, estimate), "estimate healthy backup");
    check(estimate.modelCount == 1 && estimate.recordCount == 2, "wrong selective backup estimate");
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
    ok(db.deinit({.sync = false}), "close quarantine test");
}
