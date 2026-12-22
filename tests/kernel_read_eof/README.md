# NtReadFile past the end of a file

A read that fails before it is queued returns its error and completes nothing:
no status block write, no event, no APC. Uses a 4-byte file in a temporary
directory; no game assets.

```powershell
cmake -S tests/kernel_read_eof -B build/read-eof -A x64
cmake --build build/read-eof --config Release --target kernel_read_eof_test
ctest --test-dir build/read-eof -C Release --output-on-failure
```
