# piano-abi-probe

Checks the running kernel's Darwin 26 descriptor and at-system-call ABI through libsystem_kernel: `pipe2`, `dup3`,
`fcntl(F_SETFD)`, `fcntl(F_DUPFD_CLOFORK)`, a guarded descriptor's close-on-fork flag, `getumask`, `fchflagsat`, `fsctlat` and
`guarded_ftruncate_np` (`patches/k273/0001`, `0002`, `0003` and `0005`).

```sh
make -C tooling/native/piano-abi-probe      # on the Mac: out/native-tools/piano-abi-probe/piano-abi-probe
./piano-abi-probe                           # on the tablet, as any user
```

It needs no root, forks nothing and works in its own directory under `/tmp`, which it removes. One line, exit status 0 only
when all nine pass:

- `PASS abi-probe: 9/9 checks`: a kernel with `patches/k273/0005`.
- `FAIL abi-probe: fcntl_setfd,fdupfd_clofork,fchflagsat,fsctlat (5/9)`: expected of the series through `0004`.

Apple's kernel of macOS 27.2.1 (26B131) prints `FAIL abi-probe: guarded_clofork (8/9)`: there `F_SETFD` may clear
`FD_CLOFORK` on a descriptor guarded without `GUARD_CLOSE`, and a child then gets it. `fdt_fork()` of the open XNU asserts that a
child gets no guarded descriptor, and our kernel is built with assertions, so `0005` keeps the flag.
