; A waiter interrupted and moved: CPU 1 waits on SM5 in cluster 1 (CPU 0 holds it), CPU 0 interrupts it,
; and its handler runs in cluster 2. There it takes SM7 (free), then waits on SM7 again: it's alone in
; cluster 2, so that's a deadlock. (Before the fix, the successful test-and-set in cluster 2 ended the wait
; from cluster 1 by decrementing cluster 2's count, so the deadlock was never seen.)
; Exit codes: 0 pass, 40 the deadlock package wrong.
        LIM = 0x400 << 34
        .org 0x40
start:  A1 0x1000
        XA A1
        A4 1
        SM5 1
        A2 0
        A3 16
cp:     S1 [c1_boot,A2]
        [0,A2] S1
        A2 A2+A4
        A3 A3-A4
        A0 A3
        JAN cp
        SIPI A4
w1:     S1 [c1_ready,]
        S0 S1
        JSZ w1
        A3 200
d1:     A3 A3-A4
        A0 A3
        JAN d1
        SIPI A4                         ; interrupt the waiting CPU 1
w2:     S1 [c1_done,]
        S0 S1
        JSZ w2
        S1 [0x1206,]
        S2 [dl_ws,]
        S3 S1&S2
        S0 S3\S2
        JSN bad
        S1 [0x1200,]
        S2 [pmask,]
        S1 S1&S2
        S2 [c1_ts2_p,]
        S0 S1\S2
        JSN bad
        S0 0
        EXIT S0
bad:    S7 40
        EXIT S7
c0_dl:  S7 41
        EXIT S7

; CPU 1, user mode
c1_entry: S1 1
        [c1_ready,] S1
        SM5 1,TS
c1_hang: J c1_hang
; CPU 1's handler, monitor mode with interrupts, cluster 2; its next exchange goes to 0x1200
c1_handler: A1 0x1200
        XA A1
        SM7 1,TS                        ; free: acquired
c1_ts2: SM7 1,TS                        ; held by itself, alone in cluster 2: deadlock
c1_spin: J c1_spin
; CPU 1's deadlock handler
c1_dl:  S1 1
        [c1_done,] S1
c1_spin2: J c1_spin2

        .align
c1_ready: .word 0
c1_done: .word 0
dl_ws:  .word (1 << 62) | (1 << 53)
pmask:  .word 0xFFFFFF << 32
c1_ts2_p: .word P(c1_ts2) << 32
c1_boot: .word P(c1_entry) << 32, 0, LIM, 0, LIM, (0x110 << 48) | (1 << 32), 0
        .space 9
        .org 0x1000
c0_pkg: .word P(c0_dl) << 32, 0, LIM, 0, LIM, (0x100 << 48) | (1 << 32), 1 << 32
        .space 9
        .org 0x1100
c1_pkg: .word P(c1_handler) << 32, 0, LIM, 0, LIM, (0x110 << 48) | (2 << 32), 3 << 32
        .space 9
        .org 0x1200
c1_pkg2: .word P(c1_dl) << 32, 0, LIM, 0, LIM, (0x120 << 48) | (2 << 32), 1 << 32
        .space 9
