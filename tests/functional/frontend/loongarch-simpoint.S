/* Run the SimPoint marker on an execute-only page. A second data read
 * at the marker PC fails even though the instruction fetch succeeds. */
    .text
    .globl _start
_start:
    li.w    $t0, 12
    csrwr   $t0, 0x1e               /* STLBPS */
    li.w    $t0, 12 << 24
    csrwr   $t0, 0x10               /* TLBIDX */
    li.w    $t0, 0x200000
    csrwr   $t0, 0x11               /* TLBEHI */
    li.d    $t0, 0x2000000000200013 /* TLBELO0, NR=1, NX=0 */
    csrwr   $t0, 0x12
    tlbwr
    li.w    $t0, 0x10
    csrwr   $t0, 0                  /* Enable paging. */
marker:
    ibar    0x40
    li.w    $t0, 8
    csrwr   $t0, 0                  /* Restore direct addressing. */
    li.d    $t0, 0x100d0014
    li.w    $t1, 0x3c00
    st.w    $t1, $t0, 0             /* Power off if the marker was missed. */
    .section .note.GNU-stack,"",%progbits
