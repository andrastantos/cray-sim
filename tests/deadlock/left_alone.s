; A CPU left waiting alone: CPU 1 waits on SM5 in cluster 1 (CPU 0 holds it), then CPU 0 moves to
; cluster 2. CPU 1 is now every CPU of its cluster and waits: it gets the deadlock interrupt (with WS and
; P at its test-and-set); CPU 0, which doesn't wait, doesn't.
; Exit codes: 0 pass, 30 CPU 1's package wrong, 31 deadlock interrupt on CPU 0.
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
        A1 2
        CLN A1                          ; CPU 0 leaves cluster 1
w2:     S1 [c1_done,]
        S0 S1
        JSZ w2
        S1 [0x1106,]
        S2 [dl_ws,]
        S3 S1&S2
        S0 S3\S2
        JSN bad1
        S1 [0x1100,]
        S2 [pmask,]
        S1 S1&S2
        S2 [c1_ts_p,]
        S0 S1\S2
        JSN bad1
        S0 0
        EXIT S0
bad1:   S7 30
        EXIT S7
c0_dl:  S7 31
        EXIT S7

; CPU 1, user mode
c1_entry: S1 1
        [c1_ready,] S1
c1_ts:  SM5 1,TS
c1_hang: J c1_hang
; CPU 1's deadlock handler, monitor mode
c1_handler: S1 1
        [c1_done,] S1
c1_spin: J c1_spin

        .align
c1_ready: .word 0
c1_done: .word 0
dl_ws:  .word (1 << 62) | (1 << 53)
pmask:  .word 0xFFFFFF << 32
c1_ts_p: .word P(c1_ts) << 32
c1_boot: .word P(c1_entry) << 32, 0, LIM, 0, LIM, (0x110 << 48) | (1 << 32), 0
        .space 9
        .org 0x1000
c0_pkg: .word P(c0_dl) << 32, 0, LIM, 0, LIM, (0x100 << 48) | (2 << 32), 1 << 32
        .space 9
        .org 0x1100
c1_pkg: .word P(c1_handler) << 32, 0, LIM, 0, LIM, (0x110 << 48) | (1 << 32), 1 << 32
        .space 9
