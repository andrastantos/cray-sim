; An exchange ends a waiting test-and-set. CPU 1 waits on SM5 (CPU 0 holds it) and CPU 0 interrupts it
; (SIPI): CPU 1's saved package must have WS set and P at its test-and-set. CPU 1's handler then holds SM6
; for a while, and CPU 0's test-and-set on SM6 waits for it. That isn't a deadlock, CPU 1 is running: CPU 0
; must get SM6, not a deadlock interrupt. (Before the fix cray-sim still counted CPU 1 as waiting.)
; Both CPUs in cluster 1. Exit codes: 0 pass, 10 no WS, 11 wrong P, 12 deadlock interrupt on CPU 0.
        LIM = 0x400 << 34               ; limits: 1M words
        .org 0x40
start:  A1 0x1000
        XA A1                           ; CPU 0 exchanges at 0x1000 (c0_pkg)
        A4 1
        SM5 1
; CPU 1's boot package to words 0-15, then start it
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
        A3 200                          ; let CPU 1 reach its wait
d1:     A3 A3-A4
        A0 A3
        JAN d1
        SIPI A4                         ; interrupt the waiting CPU 1
w2:     S1 [c1_done,]
        S0 S1
        JSZ w2
; CPU 1's saved package, at 0x1100
        S1 [0x1106,]
        S2 1
        S2 S2<62                        ; WS
        S3 S1&S2
        S0 S3
        JSZ no_ws
        S1 [0x1100,]
        S2 [pmask,]
        S1 S1&S2
        S2 [c1_ts_p,]
        S0 S1\S2
        JSN bad_p
        SM6 1,TS                        ; waits until CPU 1 clears SM6
        S0 0
        EXIT S0
no_ws:  S7 10
        EXIT S7
bad_p:  S7 11
        EXIT S7
c0_dl:  S7 12
        EXIT S7

; CPU 1, user mode
c1_entry: S1 1
        [c1_ready,] S1
c1_ts:  SM5 1,TS
c1_hang: J c1_hang
; CPU 1's handler, monitor mode: holds SM6 for a while
c1_handler: SM6 1
        S1 1
        [c1_done,] S1
        A4 1
        A3 3000
d2:     A3 A3-A4
        A0 A3
        JAN d2
        SM6 0
c1_spin: J c1_spin

        .align
c1_ready: .word 0
c1_done: .word 0
pmask:  .word 0xFFFFFF << 32
c1_ts_p: .word P(c1_ts) << 32
c1_boot: .word P(c1_entry) << 32, 0, LIM, 0, LIM, (0x110 << 48) | (1 << 32), 0
        .space 9
        .org 0x1000
c0_pkg: .word P(c0_dl) << 32, 0, LIM, 0, LIM, (0x100 << 48) | (1 << 32), 1 << 32
        .space 9
        .org 0x1100
c1_pkg: .word P(c1_handler) << 32, 0, LIM, 0, LIM, (0x110 << 48) | (1 << 32), 1 << 32
        .space 9
