#pragma once

inline void testSegmentCrashCases(const std::string &path) {
    namespace fs = std::filesystem;
    const auto root = fs::path(path) / "db";
    const auto open = [&](Fresh &db) {
        return db.init("/db", testConfig(), std::make_unique<HostStorage>(path));
    };
    const auto read = [](const fs::path &file) {
        std::ifstream input(file, std::ios::binary);
        check(input.good(), "cannot read segment fixture");
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto write = [](const fs::path &file, const std::string &data) {
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output.write(data.data(), data.size());
        check(output.good(), "cannot write segment fixture");
    };
    Fresh db;
    ok(open(db), "create segmented database");
    auto model = db.createModel("Records");
    ok(model, "create segmented model");
    for (unsigned i = 0; i < 40; ++i) createRecord(model.model, "row-" + std::to_string(100 + i), 1024);
    ok(db.forceSync(), "initial segmented checkpoint");
    const auto dir = fs::directory_iterator(root / "models")->path();
    const auto a = dir / "snapshot.a.msgpack";
    const auto b = dir / "snapshot.b.msgpack";
    const auto unchanged = dir / "seg-1-0.bin";
    const auto replaced = dir / "seg-1-2.bin";
    const auto staged = dir / "seg-3-2.bin";
    const auto journal = dir / FreshJournalFile;
    check(fs::file_size(a) < 1024 && fs::file_size(b) < 1024, "duplicated complete snapshots");
    const auto first = read(unchanged);
    const auto oldLast = read(replaced);
    const auto oldA = read(a);
    const auto oldB = read(b);
    createRecord(model.model, "row-140", 1024);
    ok(db.flush(), "commit change before checkpoint");
    const auto tail = read(journal);
    ok(db.forceSync(), "publish incremental checkpoint");
    check(read(unchanged) == first && !fs::exists(replaced) && !fs::exists(journal),
          "unchanged segment rewritten or obsolete data retained");
    const auto newA = read(a);
    const auto newB = read(b);
    const auto newLast = read(staged);
    ok(db.deinit({.sync = false}), "simulate checkpoint reboot");

    const auto verify = [&] {
        Fresh reopened;
        ok(open(reopened), "crash recovery");
        auto data = reopened.model("Records");
        for (unsigned i = 0; i <= 40; ++i) {
            ok(data.findById(("row-" + std::to_string(100 + i)).c_str()), "lost durable document");
        }
        ok(reopened.deinit({.sync = false}), "close without repair");
    };
    // Reconstruct interrupted media without allowing the writer's RAM to help.
    write(journal, tail);
    write(replaced, oldLast);
    write(a, oldA);
    write(b, oldB);
    write(staged, newLast.substr(0, newLast.size() / 2));
    verify();
    write(staged, newLast);
    for (size_t cut : {size_t{0}, size_t{10}, newB.size() - 1, newB.size()}) {
        write(b, newB.substr(0, cut));
        verify();
    }
    write(a, newA.substr(0, 10));
    verify();
    write(a, newA);
    verify();
    fs::remove(journal);
    fs::remove(replaced);
    auto damaged = newA;
    damaged[10] ^= 0x40; // generation corruption must not win slot selection
    write(a, damaged);
    verify();
    write(a, newA);

    // A corrupted baseline plus a newer delta must never appear complete.
    ok(open(db), "open before damage");
    auto records = db.model("Records");
    createRecord(records, "delta");
    ok(db.flush(), "journal after checkpoint");
    ok(db.deinit({.sync = false}), "close before damage");
    const auto delta = read(journal);
    auto broken = first;
    broken[32] ^= 0x01;
    write(unchanged, broken);
    auto result = open(db);
    check(!result && result.status == FreshStatus::CorruptData, "loaded delta over broken baseline");
    check(read(unchanged) == broken && read(journal) == delta, "recovery destroyed evidence");
    FreshRecovery recovery(root.string());
    std::set<std::string> candidates;
    result = recovery.salvageSegment(fs::relative(unchanged, root).string(),
        [&](size_t, const JsonDocument &doc) {
            candidates.insert(doc["_id"].as<std::string>());
            return true;
        });
    check(result.status == FreshStatus::CorruptData && result.affectedCount == candidates.size() &&
          !candidates.count("row-100") && candidates.count("row-101") && candidates.size() > 5,
          "failed to salvage healthy records in the same segment");
    write(unchanged, first);
    ok(open(db), "reopen repaired fixture");
    ok(db.model("Records").findById("delta"), "lost committed delta");

    FreshBackupEstimate estimate;
    ok(db.estimateBackup({}, estimate), "backup segmented model");
    ok(db.startBackup(), "start checkpoint backup");
    std::vector<uint8_t> archive(estimate.totalBytes);
    size_t count = 0;
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        count += db.readBackup(archive.data() + count, archive.size() - count, 50);
        if (count == archive.size() && db.backupStatus().state == FreshBackupState::Finished) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(count == archive.size(), "incomplete checkpoint archive");
    ok(db.restoreBackup(archive.data(), count, {}), "restore through segmented writer");
    ok(db.deinit({.sync = false}), "close restored segments");
    ok(open(db), "reopen restored segments");
    ok(db.model("Records").findById("delta"), "restore missed delta");
    ok(db.dropModel("Records"), "drop segmented model");
    ok(db.forceSync(), "reclaim dropped segments");
    check(fs::is_empty(root / "models"), "segment directory leaked after drop");
    ok(db.deinit({.sync = false}), "close dropped database");

    auto budget = testConfig();
    budget.maxJournalBytes = 512;
    ok(db.init("/budget", budget, std::make_unique<HostStorage>(path)), "open bounded journal");
    auto small = db.createModel("Bounded");
    ok(small, "bounded model");
    ok(db.flush(), "publish bounded baseline");
    const auto bounded = fs::directory_iterator(fs::path(path) / "budget/models")->path();
    for (unsigned i = 0; i < 10; ++i) {
        createRecord(small.model, std::to_string(i), 96);
        ok(db.flush(), "bounded flush");
        const auto log = bounded / FreshJournalFile;
        check(!fs::exists(log) || fs::file_size(log) <= budget.maxJournalBytes, "journal exceeded budget");
    }
    ok(db.deinit({.sync = false}), "close bounded journal");
    ok(db.init("/budget", budget, std::make_unique<HostStorage>(path)), "reopen bounded journal");
    for (unsigned i = 0; i < 10; ++i) {
        ok(db.model("Bounded").findById(std::to_string(i).c_str()), "bounded checkpoint lost data");
    }
    ok(db.deinit({.sync = false}), "close bounded replay");
}
