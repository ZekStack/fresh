#pragma once

inline void testJournalCrashCases(const std::string &path) {
    namespace fs = std::filesystem;
    const auto config = testConfig();
    const auto models = fs::path(path) / "journal-crash" / "models";
    const auto open = [&](Fresh &db) {
        return db.init("/journal-crash", config, std::make_unique<HostStorage>(path));
    };
    fs::path journal;
    fs::path other;
    size_t firstEnd = 0;
    size_t secondEnd = 0;
    {
        Fresh db;
        ok(open(db), "create crash fixture");
        auto items = db.createModel("Items");
        ok(items, "create crash model");
        ok(db.createModel("Other"), "create other model");
        createRecord(items.model, "old");
        ok(db.flush(), "publish crash baseline");
        createRecord(items.model, "prefix");
        ok(db.flush(), "commit first page");
        for (const auto &entry : fs::directory_iterator(models)) {
            const auto file = entry.path() / FreshJournalFile;
            if (fs::exists(file)) journal = file;
            else other = file;
        }
        check(!journal.empty() && !other.empty(), "missing journal fixture paths");
        firstEnd = fs::file_size(journal);

        ok(items.model.deleteById("old"), "stage deletion");
        createRecord(items.model, "replacement");
        ok(db.flush(), "commit delete and create together");
        secondEnd = fs::file_size(journal);
        createRecord(items.model, "last", 64);
        ok(db.flush(), "commit last page");
        ok(db.deinit({.sync = false}), "close crash fixture");
    }
    const auto read = [](const fs::path &file) {
        std::ifstream input(file, std::ios::binary);
        check(input.good(), "cannot read journal fixture");
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto write = [](const fs::path &file, const std::string &data) {
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output << data;
        output.close();
        check(output.good(), "cannot write journal fixture");
    };
    const auto bytes = read(journal);
    check(firstEnd > 0 && firstEnd < secondEnd && secondEnd < bytes.size(), "missing pages");

    // Reopen a new database instance at every possible power cut, including
    // inside the marker and exactly at each complete page boundary.
    for (size_t cut = 0; cut <= bytes.size(); ++cut) {
        write(journal, bytes.substr(0, cut));
        Fresh db;
        ok(open(db), "reopen after journal cut");
        auto items = db.model("Items");
        const auto expect = [&](const char *id, bool present) {
            const auto found = items.findById(id);
            check(present ? bool(found) : found.status == FreshStatus::DocumentNotFound,
                  std::string("wrong state for ") + id + " at cut " + std::to_string(cut));
        };
        expect("old", cut < secondEnd);
        expect("prefix", cut >= firstEnd);
        expect("replacement", cut >= secondEnd);
        expect("last", cut == bytes.size());
        const bool torn = cut && cut != firstEnd && cut != secondEnd && cut != bytes.size();
        check(db.diagnostics().degradedModelCount == size_t(torn), "wrong incomplete tail diagnostics");
        ok(db.deinit({.sync = false}), "close after journal cut");
    }

    const auto reject = [&](const std::string &damaged) {
        write(journal, damaged);
        Fresh db;
        const auto result = open(db);
        check(!result && result.status == FreshStatus::CorruptData, "accepted damaged journal");
        check(read(journal) == damaged, "failed recovery changed the journal");
    };
    // Exercise every header, payload and marker byte with valid pages on
    // either side. A bad length must never turn corruption into a short tail.
    for (size_t offset = firstEnd; offset < secondEnd; ++offset) {
        auto damaged = bytes;
        damaged[offset] ^= 0x40;
        reject(damaged);
    }
    reject(bytes.substr(0, firstEnd) + bytes.substr(secondEnd)); // entire page removed
    reject(bytes.substr(firstEnd)); // first page removed
    reject(bytes + "x"); // invalid partial header
    auto damaged = bytes.substr(0, bytes.size() - 2);
    damaged.back() ^= 1;
    reject(damaged); // invalid partial marker
    damaged = bytes;
    damaged.back() ^= 1;
    reject(damaged);
    const auto payload = bytes.find(std::string(64, 'x'), secondEnd);
    check(payload != std::string::npos, "missing final payload");
    reject(std::string(bytes).erase(payload, 48)); // short record still contains a commit

    write(journal, bytes);
    write(other, bytes);
    {
        Fresh db;
        const auto result = open(db);
        check(!result && result.status == FreshStatus::CorruptData, "accepted another model's journal");
        check(read(other) == bytes, "changed another model's journal");
    }
    fs::remove(other);

    // Recovered pages require a checkpoint before new writes. A second
    // reboot must retain that write and omit the entire uncommitted page.
    write(journal, bytes.substr(0, secondEnd - 1));
    {
        Fresh db;
        ok(open(db), "reopen before journal repair");
        auto items = db.model("Items");
        createRecord(items, "after");
        ok(db.flush(), "repair incomplete journal before append");
        check(!fs::exists(journal), "repair appended behind an incomplete page");
        ok(db.deinit({.sync = false}), "close after repair");
    }
    {
        Fresh db;
        ok(open(db), "reopen after journal repair");
        auto items = db.model("Items");
        for (const auto *id : {"old", "prefix", "after"}) ok(items.findById(id), id);
        check(items.findById("replacement").status == FreshStatus::DocumentNotFound,
              "repair partially applied an uncommitted page");
        ok(items.deleteById("old"), "stage deletion before failed sync");
        createRecord(items, "uncommitted");
        FreshTestInjectJournalSyncFailure();
        const auto failed = db.flush();
        check(!failed && failed.status == FreshStatus::FileSystemError, "ignored page data sync failure");
        ok(db.deinit({.sync = false}), "simulate power loss before retry");
    }
    {
        Fresh db;
        ok(open(db), "reopen after failed page data sync");
        auto items = db.model("Items");
        ok(items.findById("old"), "uncommitted deletion survived failed sync");
        check(items.findById("uncommitted").status == FreshStatus::DocumentNotFound &&
              db.diagnostics().degradedModelCount == 1, "failed sync published a commit marker");
        ok(db.deinit({.sync = false}), "close failed sync fixture");
    }
}
