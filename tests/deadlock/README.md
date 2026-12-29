# Deadlock and test-and-set tests

Two-CPU bare-metal programs for the test-and-set wait and the deadlock interrupt (HR-0097 pp. 70, 85). Each program ends with `EXIT 0` when the simulator behaves; its header lists the other exit codes. `run.py` runs each one single-threaded and multi-threaded; a run that hangs, because a deadlock interrupt never came, fails at the timeout.

```
python3 tests/deadlock/run.py               # all, with simulator/_bin/linux_release/cray_sim
python3 tests/deadlock/run.py --repeat 3 interrupted_wait
```

| Program | Case | Fails on |
| - | - | - |
| `deadlock_all.s` | both CPUs of cluster 1 wait on SM5: both get DL, their packages have WS and P at the test-and-set | deadlock interrupt off (hangs); no WS |
| `left_alone.s` | CPU 1 waits, CPU 0 changes cluster: CPU 1 is alone and waiting, so it gets DL; CPU 0 doesn't | interrupt off (hangs); no WS |
| `interrupted_wait.s` | CPU 1's wait is interrupted (SIPI), then CPU 0 waits on a semaphore CPU 1's handler holds: no deadlock, CPU 1 runs | the exchange not ending the wait: the cluster still counts CPU 1 and raises a **spurious deadlock** (exit 12), the bug that got the interrupt turned off in 2017; no WS |
| `wait_then_move.s` | CPU 1's wait is interrupted and its handler runs in cluster 2, takes SM7, then waits on it alone: a deadlock | the exchange not ending the wait: the stale wait is ended in cluster 2's count, which wraps, so the deadlock is missed (hangs) |

How the programs run (`jasm/jrun.py --cpus 2`): CPU 0 starts in monitor mode with interrupts (IMM), cluster 1, and moves its exchange area to 0x1000. It writes CPU 1's boot package to words 0-15 (a CPU's XA is 0 after reset) and starts it with `SIPI`. CPU 1 runs in user mode with its exchange area at 0x1100, where a monitor-mode handler package waits. The checks read the packages the exchanges saved: DL (word 6 bit 53), WS (word 6 bit 62) and P (word 0 bits 55-32).

`jasm/` is a copy of `tools/jasm` from cray-ng (assembler, runner and encoding table), so this runs from this repository alone. The programs use the `cray_disasm` syntax; see the cray-ng copy's README for the assembler.
