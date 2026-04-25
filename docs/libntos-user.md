# libntos-user

`libntos-user` is the start of the userspace NT driver ABI described in
issue #5. The first slice is intentionally small and buildable:

- `ExAllocatePoolWithTag` / `ExFreePoolWithTag` with allocation accounting.
- `KeInitializeEvent`, `KeSetEvent`, `KeResetEvent`, `KeClearEvent`, and
  `KeWaitForSingleObject` backed by `pthread_mutex` and `pthread_cond`.
- A per-thread shadow IRQL for `KeGetCurrentIrql`, `KeRaiseIrql`, and
  `KeLowerIrql`.
- `IoCreateDevice`, `IoDeleteDevice`, `IoAllocateIrp`, `IoCallDriver`, and
  `IoCompleteRequest` with simple stack and completion-routine semantics.

Build and run the smoke test:

```sh
make test-libntos-user
```

This does not replace the existing `userspace/ntfs_mock.h` path yet. It is the
Phase 0 scaffold that future NTFS tests can move to incrementally.

## Direct `.sys` loading track

Testing a compiled `ntfs.sys` directly is possible, but it is a separate layer
above the C-source linking path. It needs:

- A PE image loader for sections, relocations, and import address table binding.
- A binding table from `ntoskrnl.exe` imports to `libntos-user` functions.
- An entry-point trampoline that calls `DriverEntry`.
- Enough object, IRP, cache-manager, memory-manager, and file-system runtime ABI
  for the binary to initialize and dispatch requests.

Use this helper to see the ABI surface a `.sys` currently needs:

```sh
tools/ntos_sys_imports.py /path/to/ntfs.sys
```
