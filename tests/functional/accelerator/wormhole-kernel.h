/* Tensix TTIs in the BRISC instruction stream are rotated left by two. */
#define TTI(op) (((op##u) << 2) | ((op##u) >> 30))
static const uint32_t brisc[] = {
    0x02a00093,
    0x10102023, /* store 42 to L1[0x100] */
    TTI(0x71003f80),
    TTI(0x72020000), /* SFPLOADI + SFPSTORE, even columns 1 */
    TTI(0x71004000),
    TTI(0x72020002), /* odd columns 2 */
    TTI(0x08002000),
    TTI(0x08082000), /* MOVD2A, 16 rows */
    TTI(0x08102000),
    TTI(0x08182000),
    TTI(0x72020004),
    TTI(0x72020006), /* rows 0..3 of SrcB filled with 2 */
    TTI(0x0a002004), /* MOVD2B */
    TTI(0x71004080),
    TTI(0x72020004), /* rows 4..7 filled with 4 */
    TTI(0x72020006),
    TTI(0x0a082004),
    TTI(0x43000007),
    TTI(0x43800007), /* UNPACR_NOP, both sources valid */
    TTI(0x26000008), /* MVMUL into Dst rows 8..15 */
    0x00108093,
    0x10102223,
    0x0000006f, /* store 43 to L1[0x104], loop */
};
#undef TTI
