## What and why

## How it was tested
- [ ] New or updated tests (a bug fix has a regression test that fails without it)
- [ ] `ctest` passes; ASan/UBSan and TSan presets pass for concurrency-related changes
- [ ] Docs and `CHANGELOG.md` updated if behaviour or configuration changed

## Risk
Anything that touches parsing, caching, auth or address policy: what could go wrong?
