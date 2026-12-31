# SmartOS on Unkernel

This branch starts an x86 SmartOS port beside the FreeBSD reference.
Run the commands below from `smartos/`. Use Zig 0.16.0, LLVM 22 with
wasm-ld, make and Node 24 with WebAssembly memory64 enabled.

    make deps
    make test audit

Set KW to an existing checkout at the revision in Makefile to reuse it.
The stock kwemu library has no external Zig package dependencies.
The audit checks the tracked emulator inputs and runs Clang's static
analyzer. It does not check for published vulnerabilities in upstream
source. There is no npm dependency tree.

## First milestone

The freestanding wasm64 module runs one x86 address space per instance
with 16 MiB of simulated physical RAM. It builds the Sv48-format tables
kwemu expects, starts in 32- or 64-bit mode and returns to the caller
on traps. The adapter recognizes the illumos i386 syscall vector 0x91
and fast trap 0xd2 at the faulting PC. See illumos
`usr/src/uts/intel/sys/trap.h` and the i386 and amd64 libc `inc/SYS.h`.
This tests trap entry only. It lacks a kernel, syscall services and devices.
For local experiments only. Review kwemu's GPL terms and the CDDL before
distributing a combined build.

## Route to a Triton founder

1. Exercise the platform image's ELF interpreter and both user ABIs.
2. Bring up illumos startup, memory management, kernel threads, a console
   and a statically selected set of kernel modules. Reach a shell with real
   fork, exec, signals and timers. Then start init and SMF.
3. Add a block device with flush semantics, a persistent ZFS zones pool,
   virtual NICs and native zones. Verify a cold restart with data intact.
4. Exercise the single-node bootstrap described in
   `mariana-trench/docs/installation.md`. Run triton-fdb0 and triton-tritond,
   complete the coordinator handoff to triton-fdb1 and triton-tritond1,
   and verify the CLI after restart. Measure memory for both pairs live
   at once before assuming the browser can host them. Hardware guests and
   multi-node convergence are outside this first target.
