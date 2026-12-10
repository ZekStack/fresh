# Fresh v0.3.5 release notes

Fresh v0.3.5 improves background persistence, PSRAM placement, and update
patch ownership.

- Flush each bounded journal page once and advance durable progress after the
  page is synchronized. [PR #39](https://github.com/ZekStack/fresh/pull/39)
- Reduce internal RAM overhead for shared records and apply the configured
  memory placement to record indexes. [PR #40](https://github.com/ZekStack/fresh/pull/40),
  [PR #41](https://github.com/ZekStack/fresh/pull/41)
- Copy borrowed ArduinoJson strings before retaining update patches and reject
  overflowed patches before cloning. [PR #42](https://github.com/ZekStack/fresh/pull/42)
- Run CI on GitHub-hosted runners. [PR #43](https://github.com/ZekStack/fresh/pull/43)

See the [v0.3.4 release notes](release-notes-0.3.4.md) for the previous release.
