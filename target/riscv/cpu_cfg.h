/*
 * QEMU RISC-V CPU CFG
 *
 * Copyright (c) 2016-2017 Sagar Karandikar, sagark@eecs.berkeley.edu
 * Copyright (c) 2017-2018 SiFive, Inc.
 * Copyright (c) 2021-2023 PLCT Lab
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef RISCV_CPU_CFG_H
#define RISCV_CPU_CFG_H

/*
 * map is a 16-bit bitmap: the most significant set bit in map is the maximum
 * satp mode that is supported. It may be chosen by the user and must respect
 * what qemu implements (valid_1_10_32/64) and what the hw is capable of
 * (supported bitmap below).
 *
 * init is a 16-bit bitmap used to make sure the user selected a correct
 * configuration as per the specification.
 *
 * supported is a 16-bit bitmap used to reflect the hw capabilities.
 */
typedef struct {
    uint16_t map, init, supported;
} RISCVSATPMap;

/* Values 0 and 1 also encode the scalar-model flag in checkpoints v18-v31. */
typedef enum {
    RISCV_SCALAR_NONE,
    RISCV_SCALAR_GC,
    RISCV_SCALAR_U54,
    RISCV_SCALAR_RVA22,
} RISCVScalarModel;

struct RISCVCPUConfig {
    bool ext_zba;
    bool ext_zbb;
    bool ext_zbc;
    bool ext_zbkb;
    bool ext_zbkc;
    bool ext_zbkx;
    bool ext_zbs;
    bool ext_zca;
    bool ext_zcb;
    bool ext_zcd;
    bool ext_zce;
    bool ext_zcf;
    bool ext_zcmp;
    bool ext_zcmt;
    bool ext_zk;
    bool ext_zkn;
    bool ext_zknd;
    bool ext_zkne;
    bool ext_zknh;
    bool ext_zkr;
    bool ext_zks;
    bool ext_zksed;
    bool ext_zksh;
    bool ext_zkt;
    bool ext_zifencei;
    bool ext_zicntr;
    bool ext_zicsr;
    bool ext_zicbom;
    bool ext_zicbop;
    bool ext_zicboz;
    bool ext_zicclsm;
    bool ext_zicfilp;
    bool ext_zicfiss;
    bool ext_zicond;
    bool ext_zihintntl;
    bool ext_zihintpause;
    bool ext_zihpm;
    bool ext_zimop;
    bool ext_zcmop;
    bool ext_ztso;
    bool ext_ssnpm, ext_smnpm, ext_smmpm;
    bool ext_smstateen;
    bool ext_sstc;
    bool ext_smcntrpmf;
    bool ext_svadu;
    bool ext_svinval;
    bool ext_svnapot;
    bool ext_svpbmt;
    bool ext_svvptc;
    bool ext_zdinx;
    bool ext_zaamo;
    bool ext_zacas;
    bool ext_zama16b;
    bool ext_zabha;
    bool ext_zalrsc;
    bool ext_zalasr;
    bool ext_zawrs;
    bool ext_zfa;
    bool ext_zfbfmin;
    bool ext_zfh;
    bool ext_zfhmin;
    bool ext_zfinx;
    bool ext_zhinx;
    bool ext_zhinxmin;
    bool ext_zve32f;
    bool ext_zve32x;
    bool ext_zve64f;
    bool ext_zve64d;
    bool ext_zve64x;
    bool ext_zvbb;
    bool ext_zvabd;
    bool ext_zvbc;
    bool ext_zvkb;
    bool ext_zvkg;
    bool ext_zvkned;
    bool ext_zvknha;
    bool ext_zvknhb;
    bool ext_zvksed;
    bool ext_zvksh;
    bool ext_zvkt;
    bool ext_zvkn;
    bool ext_zvknc;
    bool ext_zvkng;
    bool ext_zvks;
    bool ext_zvksc;
    bool ext_zvksg;
    bool ext_zmmul;
    bool ext_zvfbfmin;
    bool ext_zvfbfwma;
    bool ext_zvfbfa;
    bool ext_zvfh;
    bool ext_zvfhmin;
    bool ext_smaia;
    bool ext_ssaia;
    bool ext_sscofpmf;
    bool ext_smepmp;
    bool rvv_ta_all_1s;
    bool rvv_ma_all_1s;
    bool rvv_vl_half_avl;
    bool rvv_vsetvl_x0_vill;

    uint32_t mvendorid;
    uint64_t marchid;
    uint64_t mimpid;

    /* Named features  */
    bool ext_svade;
    bool ext_zic64b;

    /*
     * Always 'true' booleans for named features
     * TCG always implement/can't be user disabled,
     * based on spec version.
     */
    bool has_priv_1_13;
    bool has_priv_1_12;
    bool has_priv_1_11;

    uint32_t pmu_mask;
    uint16_t vlenb;
    uint16_t elen;
    uint16_t cbom_blocksize;
    uint16_t cbop_blocksize;
    uint16_t cboz_blocksize;
    bool mmu;
    bool pmp;
    bool debug;
    bool misa_w;

    bool short_isa_string;
    RISCVScalarModel scalar_model;
    bool rva23u64;

#ifndef CONFIG_USER_ONLY
    uint8_t pmp_regions;
    RISCVSATPMap satp_mode;
#endif
};

/* Scalar extensions selectable in either execution mode. */
#define RISCV_OPTIONAL_SCALAR_CRYPTO(X) \
    X(zbc, ZBC) X(zbkb, ZBKB) X(zbkc, ZBKC) X(zbkx, ZBKX) \
    X(zknd, ZKND) X(zkne, ZKNE) X(zknh, ZKNH) X(zksed, ZKSED) X(zksh, ZKSH)

/* Optional instruction extensions shared by both execution modes. */
#define RISCV_OPTIONAL_ATOMIC_EXTENSIONS(X) \
    X(zabha, ZABHA) X(zalasr, ZALASR) X(zacas, ZACAS)

#define RISCV_OPTIONAL_INT_EXTENSIONS(X) \
    RISCV_OPTIONAL_SCALAR_CRYPTO(X) \
    RISCV_OPTIONAL_ATOMIC_EXTENSIONS(X)

#define RISCV_OPTIONAL_FP_EXTENSIONS(X) \
    X(zfh, ZFH) X(zfbfmin, ZFBFMIN)

#define RISCV_OPTIONAL_VECTOR_EXTENSIONS(X) \
    X(zvbc, ZVBC) X(zvkg, ZVKG) X(zvkned, ZVKNED) X(zvksed, ZVKSED) \
    X(zvknha, ZVKNHA) X(zvknhb, ZVKNHB) X(zvksh, ZVKSH) \
    X(zvfh, ZVFH) X(zvfbfmin, ZVFBFMIN) X(zvfbfwma, ZVFBFWMA)

#define RISCV_OPTIONAL_EXTENSIONS(X) \
    RISCV_OPTIONAL_INT_EXTENSIONS(X) \
    RISCV_OPTIONAL_FP_EXTENSIONS(X) \
    RISCV_OPTIONAL_VECTOR_EXTENSIONS(X)

typedef struct RISCVCPUConfig RISCVCPUConfig;

/* Extensions enabled by the vector presets beyond the RV64GC baseline. */
#define RISCV_BASELINE_EXTRA_EXTENSIONS(X) \
    X(zba) X(zbb) X(zbs) X(zcb) X(zcmop) X(zimop) X(zihpm) X(zfa) X(zicond) \
    X(zihintntl) X(zihintpause) X(zawrs) X(zfhmin) \
    X(zicbom) X(zicbop) X(zicboz) X(zicclsm)

#endif
