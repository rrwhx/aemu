#!/usr/bin/env python3
"""Generate the implemented SM100a SASS patterns from blackwell-isa, offline."""

import hashlib
import json
from pathlib import Path
import sys

SHA256 = "cc3864941a486cb734f01c5a68b18e2bdddf3dbc63a56dc45e5acd0e9e0c6c63"

# Each row names the operation, an operand signature and allowed modifiers.
# Select unambiguous forms explicitly. Many nvdisasm aliases share an opcode.
FORMS = """
NOP NOP
YIELD YIELD
EXIT EXIT
EXIT EXIT_P
BRA BRA_II
BRA BRA_II U
BRA_ANY BRA_II ANY,U
BRA BRA_P_II
BRA_NOT0 BRA_II NOT_TID0,U
BRAU BRA_P_UP_II U
BRAU_ANY BRA_UP_II ANY,U
BRX BRX_R_II
BRADIV BRA_UR_II DIV
CALL CALL_II NOINC,REL
CALL_ABS CALL_R ABS,NOINC
RET RET_R_II NODEC,REL
TRAP BPT_II TRAP
BSSY BSSY_B_II RECONVERGENT RELIABLE -
BSYNC BSYNC_B RECONVERGENT RELIABLE -
BREAK BREAK_B RELIABLE -
WARPSYNC WARPSYNC ALL
WARPSYNC_C WARPSYNC_R
WARPSYNC_C WARPSYNC_R EXCLUSIVE
WARPSYNC_C WARPSYNC_R_II COLLECTIVE
WARPSYNC WARPSYNC_II ALL,COLLECTIVE
B2R B2R_R_P RESULT
CGA_ARV UCGABAR_ARV
CGA_WAIT UCGABAR_WAIT
WORKID UGETNEXTWORKID_AURI_AURI BROADCAST SELFCAST
FENCE UTMACCTL_AURI PF IV
FENCE MEMBAR ALL,SYS ALL,CTA ALL,GPU SC,SYS CTA,SC GPU,SC
FENCE ACQBULK
NOP PREEXIT
NOP USETMAXREG_II CTAPOOL,DEALLOC
REG_ALLOC USETMAXREG_UP_II CTAPOOL,TRY_ALLOC
FENCE FENCE ASYNC,S,VIEW ASYNC,T,VIEW
NOP LDGDEPBAR
NOP CCTL IVALL
FENCE SYNCS CCTL,IVALL
FENCE CCTL_AURI C,DEEP,E,IV,LDCU
FENCE ERRBAR
FENCE CGAERRBAR
BULK_COMMIT UTMACMDFLUSH
DEPBAR DEPBAR_II_II LE
FENCE DEPBAR_II
NANOSLEEP NANOSLEEP_II
NANOSLEEP NANOSLEEP_R

S2R S2R_R_L
S2UR S2UR_UR_L
CS2R CS2R_R_L - 32
ELECT ELECT_P_UR_P
REDUCE REDUX_UR_R - OR XOR S32,SUM SUM
MINMAX CREDUX_UR_R MIN MIN,S32 MAX MAX,S32
POPC POPC_R_UR
POPC POPC_R_R
PLOP3 PLOP3_P_P_P_P_P_II_II LUT
PLOP3 PLOP3_P_P_P_P_UP_II_II LUT
UPLOP3 UPLOP3_UP_UP_UP_UP_UP_II_II LUT
P2R P2R_R_II_R_II - B1 B2 B3
R2P R2P_II_R_II
R2UR R2UR_UR_R - BROADCAST FILL
MOV MOV_R_UR SPILL
R2UR R2UR_P_UR_R - OR
UP2UR UP2UR_UR_II_UR_II - B3

MOV MOV_R_II
MOV MOV_R_R
MOV MOV_R_UR
UMOV UMOV_UR_II
UMOV UMOV_UR_UR
SEL FSEL_R_R_FI_P
SEL FSEL_R_R_R_P
SEL FSEL_R_R_UR_P
SEL SEL_R_R_II_P
SEL SEL_R_R_R_P
SEL SEL_R_R_UR_P
IABS IABS_R_R
IABS IABS_R_UR
BREV BREV_R_R
UBREV UBREV_UR_UR
UBMSK UBMSK_UR_UR_II
UBMSK UBMSK_UR_UR_UR
VHMNMX VHMNMX_R_R_R_R_P - NAN BF16_V2 BF16_V2,NAN
BMSK BMSK_R_R_R
BMSK BMSK_R_R_UR
PRMT PRMT_R_R_R_R
PRMT PRMT_R_R_R_UR
MATCH MATCH_R_R ANY
USGXT USGXT_UR_UR_II
SGXT SGXT_R_R_R U32
SGXT SGXT.U32_R_R_UR
USEL USEL_UR_UR_UR_UP
USEL USEL_UR_UR_II_UP
PRMT PRMT_R_R_II_R
PRMT PRMT_R_R_R_II
UPRMT UPRMT_UR_UR_II_UR
LOP3 LOP3_P_R_R_UR_R_II_P LUT,PAND LUT
LOP3 LOP3_P_R_R_II_R_II_P LUT
LOP3 LOP3_P_R_R_R_R_II_P LUT
VIADD VIADD_R_R_II
VIADD VIADD_R_R_UR
VIADDMNMX VIADDMNMX_R_R_R_R_P - U32
VIADDMNMX VIADDMNMX_R_R_R_R_P S16x2
VIADDMNMX VIADDMNMX_R_R_II_R_P - U32
VIADDMNMX VIADDMNMX_R_R_R_II_P - U32
VIADDMNMX VIADDMNMX_R_R_UR_R_P - U32
VIADDMNMX VIADDMNMX_R_R_R_UR_P - U32
VIMNMX VIMNMX_R_P_P_R_II_P U32 -
VIMNMX VIMNMX_R_P_P_R_R_P - U32
VIMNMX VIMNMX_R_P_P_R_UR_P - U32
LEASX LEA_R_P_R_II_II HI,SX32
LEASX LEA_R_R_R_II HI,SX32
LEASX LEA_R_R_UR_II HI,SX32
LEAHI LEA_R_R_II_R_II_P HI,X
LDL LDL_R_ARI LU
LDL LDL_R_AURI - 64 128
STL STL_AURI_R - 64 128
LDC LDC_R_cAI S8
LDCU LDCU_UR_cAI S8
SHF SHF_R_R_UR_R L,U32
ASHR SHF_R_R_UR_R HI,R,S32
SHF64HI SHF_R_R_UR_R HI,L,U64
SHF64 SHF_R_R_UR_R R,U64
ASHR SHF_R_R_II_R HI,R,S32
ASHR SHF_R_R_R_R HI,R,S32
FMUL FMUL_R_R_R D2,FTZ D4,FTZ D2
FMUL FMUL_R_R_FI D4
SHF64HI SHF_R_R_II_R HI,L,U64
SHF64 SHF_R_R_II_R R,U64 R,S64
SHF64 SHF_R_R_R_R R,U64 R,S64
SHF64HI SHF_R_R_R_R HI,L,U64
SGXT SGXT_R_R_II U32
IMAD IMAD_R_R_R_R_P X
IMAD IMAD_R_R_R_II_P X
IMAD_HI IMAD_R_R_II_R HI
IMAD IMAD_R_R_R_UR_P X
IMAD_WIDE IMAD_R_R_R_UR U32,WIDE WIDE
IMAD_HI IMAD_R_R_R_UR HI,U32
IMAD_WIDE IMAD_R_P_R_R_R U32,WIDE
IMAD_WIDE IMAD_R_P_R_UR_R U32,WIDE
IMAD_WIDE IMAD_R_R_R_R_P U32,WIDE,X
IMAD_WIDE IMAD_R_R_UR_R_P U32,WIDE,X
IMAD_HI IMAD_R_P_R_R_R HI,U32
IMAD_WIDE IMAD_R_R_II_R_P U32,WIDE,X
IMAD IMAD_R_R_II_R_P X
IMAD IMAD_R_R_R_UR U32 -
IMAD IMAD_R_R_R_II MOV,U32 MOV -
IMAD IMAD_R_R_UR_R
IMAD IMAD_R_R_II_R - U32
IMAD IMAD_R_R_R_R - U32
IMAD_WIDE IMAD_R_R_UR_R U32,WIDE WIDE
IMAD_HI IMAD_R_R_UR_R HI,U32

UIADD3 UIADD3_UR_UP_UP_UR_UR_UR
UIADD3 UIADD3_UR_UP_UP_UR_UR_UR_UP_UP X
UIADD3 UIADD3_UR_UP_UP_UR_II_UR
UIADD3 UIADD3_UR_UP_UP_UR_II_UR_UP_UP X
UIADD64 UIADD3_UR_UP_UP_UR_II_UR 64
UIADD64 UIADD3_UR_UP_UP_UR_UR_UR 64
UIMAD UIMAD_UR_UR_II_UR U32 -
UIMAD UIMAD_UR_UR_UR_UR
UIMAD UIMAD_UR_UR_UR_II
UIMAD_WIDE UIMAD_UR_UR_II_UR U32,WIDE WIDE
UIMAD_WIDE UIMAD_UR_UR_UR_UR U32,WIDE WIDE
UIMAD_WIDE UIMAD_UR_UR_UR_UR_UP U32,WIDE,X
UIMAD_WIDE UIMAD_UR_UR_II_UR_UP U32,WIDE,X
UIMAD_WIDE UIMAD_UR_UP_UR_UR_UR U32,WIDE
UIMAD_WIDE UIMAD_UR_UP_UR_II_UR U32,WIDE
USHF64 USHF_UR_UR_II_UR R,U64 R,S64
USHF64 USHF_UR_UR_UR_UR R,U64
USHF64L USHF_UR_UR_II_UR HI,L,U64
UASHR USHF_UR_UR_II_UR HI,R,S32
UASHR USHF_UR_UR_UR_UR HI,R,S32
UFLO UFLO_UR_UR U32
FLO FLO_R_UR U32
FLO FLO_R_R U32
UPOPC UPOPC_UR_UR
ULEA ULEA_UR_UP_UR_UR_II
ULEA ULEA_UR_UP_UR_II_II
ULEAHI ULEA_UR_UR_UR_II HI,SX32
ULEAHI ULEA_UR_UR_UR_II_UP HI,SX32,X
ULEAHI ULEA_UR_UP_UR_UR_UR_II HI
ULEAHI ULEA_UR_UR_UR_UR_II_UP HI,X
ULEAHI ULEA_UR_UR_II_UR_II HI
ULEAHI ULEA_UR_UR_UR_UR_II HI
ULEAHI ULEA_UR_UR_II_II HI,SX32
ULEAHI ULEA_UR_UR_II_UR_II_UP HI,X
ULEAHI ULEA_UR_UR_II_II_UP HI,SX32,X
ULOP3 ULOP3_UP_UR_UR_II_UR_II_UP LUT
ULOP3 ULOP3_UR_UR_II_UR_II_UP LUT
ULOP3 ULOP3_UP_UR_UR_UR_UR_II_UP LUT

SHFL SHFL_P_R_R_R_R IDX
SHFL SHFL_P_R_R_R_II IDX
SHFL SHFL_P_R_R_II_R UP
SHFL SHFL_P_R_R_II_II IDX
LDL LDL_R_ARI LU,S16 64,LU 128,LU
STL STL_ARI_R S16
DP2A IDP_R_R_UR_R 2A,LO,U16,U8 2A,HI,U16,U8
DP2A IDP_R_R_R_R 2A,LO,U16,U8 2A,HI,U16,U8 2A,LO,S16,S8 2A,HI,S16,S8
DP4A IDP_R_R_R_R 4A,S8,S8 4A,U8,U8
DP4A IDP_R_R_UR_R 4A,S8,S8 4A,U8,U8
IMMA IMMA_R_R_R_R 16832,S8,S8
HADD2 HADD2_R_R_R -
HADD2 HADD2_R_R_FI_FI
HFMA2 HFMA2_R_R_UR_R
BFMA2 HFMA2_R_R_UR_R BF16_V2
BADD2 HADD2_R_R_R BF16_V2
BMUL2 HMUL2_R_R_R BF16_V2
BMUL2 HMUL2_R_R_UR BF16_V2
BFMA2 HFMA2_R_R_R_R BF16_V2 BF16_V2,OOB BF16_V2,OOB,RELU
BFMA2 HFMA2_R_R_FI_FI_R BF16_V2
BFMA2 HFMA2_R_R_R_FI_FI BF16_V2
HMUL2 HMUL2_R_R_R
HMUL2 HMUL2_R_R_UR
HADD_F32 HADD2_R_R_R F32
DADD DADD_R_R_R
DADD DADD_R_R_FI
DADD DADD_R_R_UR
DMUL DMUL_R_R_R
DMUL DMUL_R_R_FI
DMUL DMUL_R_R_UR
DFMA DFMA_R_R_R_R
DFMA DFMA_R_R_FI_R
DFMA DFMA_R_R_R_FI
DFMA DFMA_R_R_UR_R
DFMA DFMA_R_R_R_UR
HFMA2 HFMA2_R_R_R_FI_FI
HFMA2 HFMA2_R_R_FI_FI_R
HFMA2 HFMA2_R_R_R_R - RELU OOB OOB,RELU
FCHK FCHK_P_R_R
FCHK FCHK_P_R_II
FCHK FCHK_P_R_UR
FMNMX FMNMX_R_R_R_P - FTZ NAN
FMNMX FMNMX_R_R_FI_P - FTZ
FMNMX3 FMNMX3_R_R_R_R_P - FTZ
FMNMX3 FMNMX3_R_R_FI_R_P - FTZ
FMNMX FMNMX_R_R_UR_P - NAN FTZ

LDC LDC_R_cAI U16 U8
LDCU LDCU_UR_cAI U16 U8
LDG LDG_R_ARI E E,GPU,STRONG E,LTC128B 64,E 64,E,LTC128B 128,E 128,E,LTC128B
LDG LDG_R_ARURI E E,LTC128B 64,E,LTC128B 128,E,LTC128B
STG STG_ARI_R E E,GPU,STRONG 64,E 128,E
STG STG_ARURI_R E 64,E 128,E
LOAD LD_R_ARI E 64,E 128,E
LOAD LD_R_dARI E 64,E 128,E E,U16 E,U8 E,S8
LOAD LD_R_dARI E,GPU,STRONG 64,E,GPU,STRONG 128,E,GPU,STRONG E,GPU,STRONG,U16
LOAD LD_R_dARI E,STRONG,SYS 64,E,STRONG,SYS 128,E,STRONG,SYS
STORE ST_ARI_R E 64,E 128,E
STORE ST_dARI_R E E,U16 E,U8 64,E 128,E 128,E,STRONG,SYS
STORE ST_ARURI_R 64,E
STORE ST_dARI_R E,GPU,STRONG,U16 E,GPU,STRONG E,STRONG,SYS 64,E,GPU,STRONG 128,E,GPU,STRONG
LDGSTS LDGSTS_ARI_ARURI_P E,LTC128B 64,E,LTC128B 128,E,LTC128B
LDGSTS LDGSTS_ARI_dARI_P E 64,E 128,E
LDGSTS LDGSTS_ARURI_ARI E,LTC128B 64,E,LTC128B 128,E,LTC128B
LDSM LDSM_R_ARURI 16,M88 16,2,M88 16,4,M88
LDSM LDSM_R_ARI 16,M88 16,2,M88 16,4,M88
LDSM LDSM_R_ARI 16,MT88 16,2,MT88 16,4,MT88
LDSM LDSM_R_ARURI 16,MT88 16,2,MT88 16,4,MT88
MOVM MOVM.16.MT88_R_R
STSM STSM_ARI_R 16,M88 16,2,M88 16,4,M88 16,MT88 16,2,MT88 16,4,MT88
MBINIT SYNCS_UR_AURI_UR 64,EXCH
MBWAIT SYNCS_P_ARURI_R PHASECHK,TRANS64 PHASECHK,TRANS64,TRYWAIT
MBWAIT SYNCS_P_AURI_R PHASECHK,TRANS64,TRYWAIT
STAS STAS_ARI_R - 64 128
HMMA HMMA_R_R_R_R 16816,F32 16816,F16
HMMA_BF HMMA_R_R_R_R 16816,BF16,F32
HMMA_TF HMMA_R_R_R_R 1688,F32,TF32
TMALLOC UTCATOMSWS_UP_UR_UR FIND_AND_SET 2CTA,ALIGN,FIND_AND_SET ALIGN,FIND_AND_SET
TMFREE UTCATOMSWS_UR_UR AND
RELEASE UVIRTCOUNT_II DEALLOC,SMPOOL
COMMIT UTCBAR_AURI_UR
COMMIT2 UTCBAR_AURI_UR_UR 2CTA,MULTICAST MULTICAST
"""


def forms():
    for line in FORMS.splitlines():
        if not line:
            continue
        op, key, *modes = line.split()
        for mode in modes or ["-"]:
            yield op, key, mode if mode != "-" else ""
    # Each compare family has a complete four-bit relation field.
    # Use the database's LT layout as the template for each logic mode.
    for src in ("R", "FI", "UR"):
        half = "FI_FI" if src == "FI" else src
        for logic in ("AND", "OR", "XOR"):
            mode = ",".join(sorted(("LT", logic)))
            yield "FSET", f"FSET_R_R_{src}_P", ",".join(sorted(("BF", "LT", logic)))
            yield "FSETP", f"FSETP_P_P_R_{src}_P", mode
            yield "HSETP", f"HSETP2_P_P_R_{half}_P", mode
            yield "DSETP", f"DSETP_P_P_R_{src}_P", mode
    for src in ("R", "FI", "UR"):
        # The FP64 refinement seeds consume a single high word.
        for op in ("RCP64H", "RSQ64H"):
            yield op, f"MUFU_R_{src}", op
        for op in ("RCP", "RSQ", "SQRT", "EX2", "LG2", "SIN", "COS", "TANH"):
            yield op, f"MUFU_R_{src}", op
            for fmt in ("F16", "BF16"):
                yield op, f"MUFU_R_{src}", ",".join(sorted((fmt, op)))
        for op in ("FADD", "FMUL", "FFMA"):
            key = f"{op}_R_R_{src}" + ("_R" if op == "FFMA" else "")
            yield op, key, ""
            if op == "FFMA" and src != "R":
                yield op, f"FFMA_R_R_R_{src}", ""
    for src in ("R", "II", "UR"):
        for mode in ("", "X"):
            key = f"IADD3_R_P_P_R_{src}_R" + ("_P_P" if mode else "")
            yield "IADD3", key, mode
        yield "LEA", f"LEA_R_P_R_{src}_II_P", "X"
        yield "LEASX", f"LEA_R_P_R_{src}_II_P", "HI,SX32,X"
        yield "LEASX", f"LEA_R_R_{src}_II_P", "HI,SX32,X"
        yield "LEAHI", f"LEA_R_P_R_{src}_R_II", "HI"
        if src != "II":
            yield "LEA", f"LEA_R_P_R_{src}_II", ""
            yield "LEAHI", f"LEA_R_P_R_{src}_R_II_P", "HI,X"
        else:
            yield "LEA", "LEA_R_P_R_II_II", ""
        if src != "UR":
            yield "IMAD_HI", f"IMAD_R_R_{src}_R", "HI,U32"
            for mode in ("WIDE", "U32,WIDE"):
                yield "IMAD_WIDE", f"IMAD_R_R_{src}_R", mode
            for op in ("SHF", "USHF"):
                reg = "UR" if op == "USHF" else "R"
                yield op, f"{op}_{reg}_{reg}_{reg if src == 'R' else src}_{reg}", "L,U32"
    for n in ("", "64", "128"):
        if n != "128":
            yield "LDC", "LDC_R_cAI", n
        yield "LDCU", "LDCU_UR_cAI", n
    for n in ("", "64", "128", "U8", "U16", "S8", "S16"):
        if n != "S8":
            yield "LDL", "LDL_R_ARI", n
        if not n.startswith("S"):
            yield "STL", "STL_ARI_R", n
        for o, name in (("LDS", "LDS_R_ARI"), ("STS", "STS_ARI_R"),
                        ("LDS", "LDS_R_ARURI"), ("STS", "STS_ARURI_R")):
            if o.startswith("ST") and n.startswith("S"):
                continue
            yield o, name, n


SCHEDULE_MASK = ((1 << 21) - 1) << 105
OPCODE_MASK = 0xfff
INSN_MASK = (1 << 128) - 1
FP16_SAT_FTZ = (1 << 77) | (1 << 80)


def pattern(op, entry):
    base = int(entry["and_base"], 16)
    # Ignore scheduling and register-reuse hints. Some measured masks omit
    # operand bits that were constant across a particular corpus.
    variable = int(entry["variable_mask"], 16) | SCHEDULE_MASK
    for field in entry["fields"]:
        if field["extraction"] in ("reg", "ureg", "guard", "tmem_ur", "gdesc_ur"):
            variable |= ((1 << field["bits"]) - 1) << field["shift"]
    if op == "VIMNMX" and (base & 0xfff) == 0x848:
        variable |= 0xf000 | (0xffffffffffff << 16) | (15 << 87)
    if op in ("FCHK", "FMNMX3") and (base & 0xfff) in (0x902, 0x876):
        variable |= 0xffffffff << 32
    if op == "FCHK":
        variable |= 0xf000 | (7 << 81)
    if op == "HADD2" and (base & 0xfff) == 0x430:
        variable |= (0xffffffff << 32) | (15 << 72)
    if op in ("HADD2", "HMUL2", "HFMA2") and not base & (1 << 76):
        # FTZ and SAT are independent. RELU replaces SAT and OOB
        # fixes bits 76 and 80 together.
        variable |= (1 << 80) if base & (1 << 79) else FP16_SAT_FTZ
        variable |= 0xf000
    if op in ("DP4A", "DP2A"):
        variable |= 0xf000 | (3 << 73)  # guard and independent byte signedness
    if op in ("DADD", "DMUL", "DFMA"):
        variable |= 3 << 78  # rounding mode
    if op in ("BSSY", "BSYNC", "BREAK"):
        variable |= 0xf000 | (15 << 16)
    if op == "BREAK":
        variable |= 15 << 87
    if op == "BSSY":
        variable |= ((1 << 48) - 1) << 32
    if op == "IMAD" and (base & 0xfff) == 0x824:
        variable |= 0xffffffff << 32
    if op in ("ULEA", "ULEAHI", "SHF64HI"):
        variable |= 0xf000
    if op == "IMAD_WIDE" and (base & 0xfff) == 0x225:
        variable |= 7 << 81
    # The R,R,R,imm form uses all 32 bits as permutation data.
    # The selector in R,R,imm,R is only 16 bits.
    if op == "PRMT":
        variable |= 0xf000
        if (base & 0xfff) == 0x416:
            variable |= 0xffffffff << 32
    if op in ("FADD", "FMUL", "FFMA"):
        variable |= 15 << 77  # SAT, rounding mode, FTZ
    if op in ("FLO", "UFLO"):
        variable |= 0xf000 | (3 << 73)  # signed and shift-amount forms
    if op in ("SHF", "USHF"):
        variable |= 0xf000 | (0x11800 << 64)  # wrap, right, high
    if op == "IMAD_HI":
        variable |= 0xf000 | (1 << 73)  # signed product
    if op == "IMAD" and (base & 0xfff) == 0xe24:
        variable |= (255 << 24) | (15 << 87)  # multiplicand and carry input
    if op == "IMAD_HI" and (base & 0xfff) in (0x827, 0xc27):
        variable |= 7 << 81
    if op == "IMAD_HI" and (base & 0xfff) == 0x827:
        variable |= 0xf000 | (0xffffffffffff << 16) | (255 << 64)
    if op == "IMAD" and (base & 0xfff) == 0x424:
        variable |= 0xf000 | (0xffffffffffff << 16) | (255 << 64) | (15 << 87)
    if op in ("FSET", "FSETP", "HSETP", "DSETP"):
        variable |= 15 << 76
        if op != "DSETP":
            variable |= 1 << 80  # FTZ
        if op == "HSETP":
            variable |= 1 << 65  # BF16_V2
    if op in ("LDG", "STG") and (base & 0xffe) != 0x97e:
        variable |= 0xf000 | (255 << 24) | (0xffffff << 40)
    if op in ("LDL", "STL"):
        variable |= 0xf000 | (0xffffff << 40) | (255 << 24)
    if op in ("USGXT", "SGXT", "ULOP3", "USHF64L"):
        variable |= 0xf000
    if op in ("SGXT", "USGXT"):
        variable |= (1 << 73) | (1 << 75)  # signed and wrap
    if op == "UIMAD_WIDE":
        variable |= 0xf000 | (7 << 81)
        if base & (1 << 74):  # .X takes a uniform carry predicate
            variable |= 15 << 87
    if op == "SHFL":
        # IDX, UP, DOWN and BFLY share all four index/clamp forms.
        variable |= 3 << 58
    if op == "MATCH":
        # Key width, ANY/ALL and the optional ALL result predicate.
        variable |= (1 << 73) | (1 << 79) | (7 << 81)
    if op == "NANOSLEEP":
        variable |= 1 << 84  # SYNCS with an immediate or register timeout
    if op == "BULK_COMMIT":
        variable |= 0xf000  # uniform predicate
    if op == "FENCE" and (base & 0xfff) == 0x9b9:
        variable |= 255 << 24
    if op == "TMALLOC":
        variable |= (255 << 32) | (7 << 81) | 0xf000
    if op == "TRAP":
        variable |= 0x3fffffff << 34
    if op in ("S2R", "S2UR"):
        variable |= 255 << 72
    if op == "IMMA":
        # ptxas 12.8: K16/K32, independent signedness and .SAT.
        variable |= 0x45800 << 64
    if op in ("HMMA", "HMMA_BF") and (base >> 64) & 0x1000:
        variable |= 1 << 75  # 1688 and 16816 with FP32 accumulators
    if op == "UPLOP3":
        variable |= (0x7ffffff << 64) | (255 << 16) | 0xf000
    if op == "UIMAD":
        variable |= (1 << 73) | 0xf000
        if (base & 0xe00) == 0x800:
            variable |= 0xffffffff << 32
    if op in ("COMMIT2", "WORKID"):
        variable |= 0xf000 | (0xffff << 24)
        if op == "COMMIT2":
            variable |= 255 << 64
    if op in ("ARRIVE", "MBWAIT"):
        variable |= 0xf000 | (0xffffffffffff << 24)
        if op == "ARRIVE":
            variable |= 255 << 16
    if op in ("LDC", "LDCU"):
        # Register index, bank and displacement share the direct encoding.
        variable |= (255 << 24) | (((1 << 22) - 1) << 37)
    if op in ("LDSM", "STSM"):
        # Base register, signed displacement and optional uniform offset.
        variable |= (255 << 24) | (0xffffff << 40)
        if op == "STSM" or base & (1 << 91):
            variable |= 255 << 32
    if op in ("LOAD", "STORE") and (base >> 91) & 1:
        # Generic strong loads/stores have the same operands as their
        # relaxed forms. Some SYS samples use just one descriptor pair.
        variable |= 0xf000 | (0xffffffffff << 24) | (255 << (16 if op == "LOAD" else 64))
    if op == "LDGSTS":
        # The source predicate, ZFILL and L2 prefetch size are independent
        # of the addressing form. Only 16-byte cp.async permits BYPASS.
        variable |= (15 << 87) | (1 << 82) | (3 << 72) | (((1 << 56) - 1) << 16) | 0xf000
        if ((base >> 74) & 3) == 2:
            variable |= 1 << 81
        if (base & 0xfff) == 0xdae:
            # The uniform shared base can be paired with a cache policy.
            variable |= 1 << 76
    if op in ("B2R", "FENCE", "NOP"):
        variable |= 0xf000
        for field in entry["fields"]:
            if field["extraction"] == "pred":
                variable |= 7 << field["shift"]
    if op in ("CALL", "RET", "BRA_ANY", "BRX"):
        # Relative transfers use BRA's split displacement. The original
        # samples only varied a few bits of the function offsets.
        variable |= (255 << 16) | (((1 << 48) - 1) << 34)
    mask = INSN_MASK & ~(variable & ~OPCODE_MASK)
    return mask, base & mask


def add_pattern(table, op, mask, value):
    """Reject ambiguous decodes and discard rules covered by a broader one."""
    if (mask & OPCODE_MASK) != OPCODE_MASK or value & ~mask:
        raise SystemExit(f"Invalid {op} pattern {value:#x} / {mask:#x}")
    rows = table.setdefault(value & OPCODE_MASK, {})
    for (other_mask, other_value), other in list(rows.items()):
        # Two patterns overlap exactly when their common fixed bits agree.
        common = mask & other_mask
        if (value ^ other_value) & common:
            continue
        if op != other:
            raise SystemExit(f"Ambiguous {op} and {other} at {value | other_value:#034x}")
        if common == other_mask:
            return  # The existing rule already accepts the entire new one.
        if common == mask:
            del rows[other_mask, other_value]
    rows[mask, value] = op


def add_encoding(table, op, lo, hi, operands):
    mask = INSN_MASK & ~(SCHEDULE_MASK | 0xf000 | operands)
    add_pattern(table, op, mask, ((hi << 64) | lo) & mask)


def quad_arithmetic(table):
    # PTX 9.4 SM100a vector arithmetic. N3210 selects four packed
    # nibbles, N6420 the low nibble from each byte. Other formats
    # use B3210. Leave unobserved permutations out of the decoder.
    formats = [(i, 0) for i in (0, 1, 3, 4, 7)] + [(5, 6), (5, 7)]
    common = (0xffff << 16) | (0x5000000 << 64)
    for a, sa in formats:
        flags = (a << 13) | (sa << 10)
        add_encoding(table, "QADD4", 0x27d, flags, common | (0x1000ff << 64))
        for b, sb in formats:
            ab = common | (255 << 32)
            add_encoding(table, "QMUL4", 0x27c | sb << 59, flags | b << 16, ab)
            add_encoding(table, "QFMA4", 0x27b | sb << 59, flags | b << 16, ab | (255 << 64))


def mixed_arithmetic(table):
    # Each mixed instruction widens selected halves to FP32. The final
    # addend is a full register, including on the two-input form.
    regs = (0xffffff << 16) | (3 << 62)
    flags = (3 << 72) | (7 << 77) | (1 << 82) | (1 << 83)
    add_encoding(table, "FHADD", 0x221, 0x20000, regs | flags)
    add_encoding(table, "FHFMA", 0x223, 0x20000,
                 regs | flags | (0xcff << 64) | (1 << 80) | (1 << 84))
    add_encoding(table, "VABSDIFF", 0x214, 0xe0000, (0xffffff << 16) | (0x2ff << 64))
    add_encoding(table, "VABSDIFF", 0x414, 0xe0000, (0xffffffffffff << 16) | (0x2ff << 64))
    # PTX saturating add/subtract test the three sign bits with PLOP3.
    for code, flags in ((0x21f, 0), (0xc1f, 0x8000000)):
        add_encoding(table, "PLOP_SIGN", code, flags, (0xffffff << 16) | (0x7effff << 64))
    for code, fields in ((0x236, 0xffffff), (0x836, 0xffffffffffff)):
        add_encoding(table, "VIADD", code, 0x200, fields << 16)  # VIADD.16x2


def paired_arithmetic(table):
    # Selectors follow the arithmetic role of a source. FFMA2 can put
    # its multiplier or its addend in the uniform or immediate slot.
    a = (0xffff << 16) | (3 << 72) | (7 << 78) | (7 << 81)
    b = (255 << 32) | (3 << 62)
    c = (255 << 64) | (3 << 74)
    # A and the addend each have an extra high-element sign flip (.NP).
    mul, add = 3 << 87, 7 << 84
    for op, reg, uniform, imm, shift in (("FADD2", 0x24b, 0xe4b, 0x44b, 20),
                                         ("FMUL2", 0x24a, 0xc4a, 0x84a, 23)):
        fields = a | b | (add if op == "FADD2" else mul)
        add_encoding(table, op, reg, 0, fields)
        add_encoding(table, op, uniform, 0x8000000, fields)
        add_encoding(table, op, imm, 2 << shift, a | (0xffffffff << 32))
    for code in (0x249, 0xc49, 0xe49):
        add_encoding(table, "FFMA2", code, 0 if code == 0x249 else 0x8000000,
                     a | b | c | mul | add)
    for code, scalar, select in ((0x449, 0x200000, mul), (0x849, 0x1000000, add)):
        add_encoding(table, "FFMA2", code, scalar, a | (0xffffffff << 32) | c | select)


def conversions(table):
    # CREDUX.F32 has independent MIN, ABS and NaN bits.
    add_encoding(table, "FREDUCE", 0x2cc, 0x400, (0xffff << 16) | (7 << 77))
    # F2FP.PACK_AB writes A high and B low. The two rounding bits
    # are either both clear (nearest even) or both set (towards zero).
    registers = (255 << 16) | (255 << 32)
    for code, flags in ((0x23e, 0), (0xc3e, 0x8000000), (0x83e, 0)):
        inputs = (0xffffffffffff << 16) if code == 0x83e else (0xffffff << 16)
        for rounding in (0, 0x18000):
            add_encoding(table, "PACK", code, flags | rounding | 0xff,
                         inputs | (7 << 75))
            # A single half uses MERGE_C with RZ as the upper half.
            if code != 0x83e:
                add_encoding(table, "PACK", 0xff000000 | code, flags | rounding | 0x40ff,
                             registers | (7 << 75))
    for rounding in (0, 0x18000):
        add_encoding(table, "TF32", 0xff00023e, 0x24050ff | rounding,
                     registers | (1 << 75) | (1 << 77))
    # F2FP consumes two FP32 operands or the halves of a single
    # operand. The merge source supplies the next pair of results.
    for mode in (0x2070, 0x6060, 0x6070, 0x8060, 0x8070):
        add_encoding(table, "QUANTIZE", 0x23e, 0x4000000 | (mode << 8),
                     registers | (255 << 24) | (255 << 64) | (1 << 75))
    for fmt in (4, 6):
        add_encoding(table, "DEQUANTIZE", 0xff00083e, 0x20000ff | (fmt << 8),
                     (255 << 16) | (0xffff << 32))
    # UE8M0 block scales have two rounding modes and optional saturation.
    scale_fields = registers | (255 << 64) | (1 << 77) | (1 << 79)
    add_encoding(table, "PACK_SCALE", 0x23e, 0x4c14000, scale_fields | (255 << 24))
    for code, flags in ((0x23e, 0), (0xc3e, 0x8000000)):
        add_encoding(table, "PACK_SCALE", 0xff000000 | code, flags | 0x4c90200, scale_fields)
        add_encoding(table, "UNPACK_SCALE", 0xff000000 | code, flags | 0x20816ff, registers)
        for mode in (0x8022, 0x8032):
            add_encoding(table, "QUANTIZE", 0xff000000 | code, flags | 0x4000000 | (mode << 8),
                         registers | (255 << 64) | (1 << 75))
        # UNPACK_B selects either halfword. A pair of FP4 elements
        # occupies one byte, so E2M1 also selects a byte within it.
        for mode in (4, 6, 0x402, 0x404, 0x406):
            selector = (1 << 88) | ((1 << 72) if mode == 0x402 else 0)
            add_encoding(table, "DEQUANTIZE", 0xff000000 | code, flags | 0x20000ff | (mode << 8),
                         registers | selector | (1 << 75))
    # Register, inline constant and uniform source. Packed instructions
    # use the same source field but their opcode has bit 8 clear.
    for src, flags in ((0x300, 0), (0x900, 0), (0xd00, 0x8000000)):
        immediate = src == 0x900
        operand = (255 << 16) | ((0xffffffff if immediate else 255) << 32)
        # Bit 76 selects signed saturation. I2IP.S32.SAT takes the low
        # 28 or 24 bits of C for sub-byte results, and RZ for halfwords.
        packed = src & ~0x100
        add_encoding(table, "I2I", packed | 0x38, flags, operand | (3 << 76))
        pack = operand | (255 << 24) | (1 << 76)
        add_encoding(table, "I2IP", packed | 0x39, flags | 0x24ff, pack)
        for mode in (0x4700, 0x6600):
            add_encoding(table, "I2IP", packed | 0x39, flags | mode, pack | (255 << 64))
        # Byte results merge either half of C. F2IP permits RN and TRUNC.
        half = pack | (0x1ff << 64)
        add_encoding(table, "I2IP", packed | 0x39, flags | 0x400, half)
        for rounding in (0, 3):
            add_encoding(table, "F2IP", packed | 0x43, flags | 0x400 | rounding << 14, half)
        fields = operand | (3 << 78)
        mods = fields if immediate else fields | (3 << 62)
        # Float type codes 1..4 are F16, F32, F64 and BF16.
        for width in range(2 if immediate else 0, 4):
            selector = ((3 if width == 0 else 1) << 60) if width < 2 else 0
            for result in (1, 2, 3, 4):
                code = 0x12 if width == 3 or result == 3 else 6
                add_encoding(table, "I2F", src | code, flags | width << 20 | result << 11,
                             fields | selector | (1 << 74))
        # F2I has a distinct signed-destination bit and NTZ flag.
        for width in (1, 2, 3, 4):
            inputs = mods
            if width in (1, 4):
                inputs = mods & ~(0xffff << 48) if immediate else mods | (1 << 60)
            for result in range(4):
                code = 0x11 if width == 3 or result == 3 else 5
                add_encoding(table, "F2I", src | code, flags | width << 20 | result << 11,
                             inputs | (1 << 72) | (1 << 77) | (1 << 80))
        if immediate:
            continue
        for width in (1, 2, 3):
            selector = 1 << 60 if width == 1 else 0
            add_encoding(table, "FRND", src | (0x13 if width == 3 else 7),
                         flags | width << 20 | width << 11, mods | selector | (1 << 80))
        for width, result in ((1, 3), (2, 3), (3, 1), (3, 2)):
            add_encoding(table, "F2F", src | 0x10, flags | width << 20 | result << 11,
                         mods | ((1 << 60) if width == 1 else 0))
        add_encoding(table, "F2F", src | 0x10, flags | 0x302000, mods)
        for dst in (0x800, 0x2000):
            add_encoding(table, "F2F", src | 4, flags | 0x200000 | dst, mods | (1 << 80))
        for rounding in (0, 3):  # I2FP.F32 accepts only RN and RZ
            add_encoding(table, "I2F", packed | 0x45, flags | 0x201000 | rounding << 14,
                         operand | (1 << 74))


def global_memory(table):
    # Descriptor loads and stores use the same L1 policy and scope bits.
    # The load's L2 prefetch size moves for the split-register 256-bit form.
    def access(op, lo, flags, fields):
        load = op == "LDG"
        if load:
            fields |= 3 << (73 if (lo & 0xfff) == 0x97e else 68)
        # STRONG.SM, STRONG.GPU and STRONG.SYS.
        for scope in (0xb000, 0xf000, 0x15000):
            add_encoding(table, op, lo, flags | 0x100000 | scope, fields)
        # Weak accesses may request EF/default/EU/NA (0,1,4,5)
        # or EL/LU (2,3). LU and CONSTANT are load-only.
        flags |= 0x1000
        if load:
            fields |= 1 << 79
        add_encoding(table, op, lo, flags, fields | (5 << 84))
        add_encoding(table, op, lo, flags | 0x200000, fields | (int(load) << 84))

    for kind in range(7):
        access("LDG", 0x981, 0xc0e0100 | kind << 9, ((1 << 48) - 1) << 16)
        access("STG", 0x986, 0xc000100 | kind << 9, ((1 << 48) - 1) << 24)
    access("LDG", 0xfe0000000000097e, 0x8020900, (((1 << 41) - 1) << 16) | (255 << 64))
    access("STG", 0xf80000000000097f, 0xf020800, (((1 << 43) - 1) << 16) | (255 << 64))
    # Ordinary prefetch has no data effect. A proxy fence must drain
    # queued transfers even when the selected address space is global.
    for hint in (0x100, 0x800100, 0x4800100):  # CCTL.E.PF1, PF2, PML2
        add_encoding(table, "NOP", 0x98f, hint, ((1 << 40) - 1) << 24)
    add_encoding(table, "FENCE", 0x3c6, 0x100, 0)  # FENCE.VIEW.ASYNC.G


def atomic_forms(table):
    # Integer atomics use a common operator field (90:87) and type field
    # (75:73). Keep shared, global and return-free encodings distinct.
    regs = ((1 << 48) - 1) << 16
    desc = 255 << 64
    pred = 7 << 81
    # STRONG.SM and STRONG.GPU differ in bit 78. STRONG.SYS uses
    # a separate encoding. All scopes serialize on the same interpreter.
    scopes = ((0xa000, 1 << 78), (0x14000, 0))
    # red.async.release.global.add uses a uniform address and addend.
    # U32, S32 and 64-bit addition have GPU and system scopes.
    for kind in range(3):
        for scope in (0xe000, 0x14000):
            add_encoding(table, "UREDGR", 0x378, 0x8080000 | scope | kind << 9,
                         ((1 << 40) - 1) << 24)
    # ATOMS.POPC.INC.32 RZ, [R+UR+disp]. ptxas uses ordinary ATOMS.ADD
    # when the caller needs the old value. There is no source register.
    add_encoding(table, "ATOMS_INC", 0xff0f8c, 0xd800000, (255 << 24) | (0xffffff << 40) | desc)
    for kind in range(5):
        for fn in range(9):
            if kind == 4 and fn != 8:  # 128-bit exchange only
                continue
            if fn in (3, 4) and kind != 0:  # INC and DEC
                continue
            if kind in (1, 3) and fn not in (0, 1, 2):
                continue
            bits = (fn << 23) | (kind << 9)
            if kind <= 1 or fn == 8:
                add_encoding(table, "ATOMS", 0x38c, bits, regs)
                add_encoding(table, "ATOMS", 0x98c | (255 << 24), bits | 0x8000000,
                             (regs & ~(255 << 24)) | desc)
            for scope, extra in scopes:
                add_encoding(table, "ATOMG", 0x3a8,
                             bits | scope | 0x100100, regs | pred | extra)
                for code, op in ((0x9a8, "ATOMG"), (0x98a, "ATOM_GENERIC")):
                    add_encoding(table, op, code | (1 << 63), bits | scope | 0x8101100,
                                 (regs & ~(1 << 63)) | desc | pred | extra)
                if fn < 8:
                    add_encoding(table, "REDG", 0x98e, bits | scope | 0xc120100,
                                 (regs & ~(255 << 16)) | desc | extra)
        if kind in (0, 2, 4):
            add_encoding(table, "CAS_SHARED", 0x38d, kind << 9, regs | desc)
            for scope, extra in scopes:
                for code, op in ((0x3a9, "CAS"), (0x38b, "CAS_GENERIC")):
                    add_encoding(table, op, code, (kind << 9) | scope | 0x100100,
                                 regs | desc | pred | extra)
    for wide in (0, 0x400):
        add_encoding(table, "CAS_SPIN", 0x58d, 0x1800000 | wide,
                     ((1 << 40) - 1) << 24 | pred | desc)
    # Generic floating atomics may fall back to shared CAS.
    add_encoding(table, "QSPC_SHARED", 0xff03aa, 0x500, (0xffffffffff << 24) | pred)
    add_encoding(table, "ATOM_FP", 0x3a3, 0x1eff00, regs | pred)
    add_encoding(table, "REDG", 0x98e, 0x10e300, regs & ~(255 << 16))
    # Bits 76:73 select F16/BF16 pairs (0..5), F32 with or without
    # FTZ (9..14), or F64 (15). Only half types support MIN and MAX.
    half_types = range(6)
    add_types = (*half_types, *range(9, 16))
    for fn, kinds in enumerate((add_types, half_types, half_types)):
        for kind in kinds:
            for scope, extra in scopes:
                bits = (fn << 24) | (kind << 9) | scope
                for code, op in ((0x9a2, "ATOM_FP_GENERIC"), (0x9a3, "ATOM_FP")):
                    add_encoding(table, op, code | (1 << 63), bits | 0xc100100,
                                 (regs & ~(1 << 63)) | desc | pred | extra)
                add_encoding(table, "RED_FP", 0x9a6, bits | 0xc120100,
                             (regs & ~(255 << 16)) | desc | extra)


def half_arithmetic(table):
    # Uniform and immediate sources missing from the measured forms.
    uniform = (0xffffff << 16) | (3 << 60) | (3 << 74)
    add_encoding(table, "BADD2", 0xe30, 0x8200000, uniform)
    for op, code in (("HADD2", 0xe30), ("HMUL2", 0xc32)):
        add_encoding(table, op, code, 0x8000000, uniform | FP16_SAT_FTZ)
    literal = (0xffffffffffff << 16) | (15 << 72)
    add_encoding(table, "HMUL2", 0x832, 0, literal | FP16_SAT_FTZ)
    # Either the multiplier or the addend can be an immediate pair.
    for code in (0x431, 0x831):
        fields = literal | (255 << 64) | (15 << 81)
        add_encoding(table, "HFMA2", code, 0x11000, fields)  # OOB
        add_encoding(table, "HFMA2", code, 0x3808000, fields | (1 << 80))  # RELU
        add_encoding(table, "HFMA2", code, 0x3819000, fields)  # OOB.RELU


def half_comparisons(table):
    # HMNMX2 and HSET2 use different opcodes for a literal or a uniform B.
    # The register forms also encode broadcast, abs and negation per input.
    for minmax, compare, flags in ((0x240, 0x233, 0), (0x840, 0x433, 0),
                                   (0xc40, 0xe33, 0x8000000)):
        src_b = (0xffffffff << 32) if minmax == 0x840 else (255 << 32) | (15 << 60)
        operands = (0xffff << 16) | src_b | (15 << 72) | (15 << 87)
        # FTZ, NAN, XORSIGN and BF16_V2.
        add_encoding(table, "HMNMX2", minmax, flags, operands | (7 << 80) | (1 << 85))
        # Comparison, FTZ, BF16_V2 and floating or integer true value.
        fields = operands | (31 << 76) | (1 << 65) | (1 << 71)
        for logic in range(3):  # AND, OR, XOR with the input predicate
            add_encoding(table, "HSET2", compare, flags | logic << 5, fields)


def convolution_ops(table):
    # Additional CUDA compiler forms in cuDNN and cuSPARSELt.
    add_encoding(table, "USHF64L", 0x299, 0x8010200, (0xffffff << 16) | (255 << 64))
    regs = (0xffffff << 16) | (255 << 64)
    guard = 15 << 87
    add_encoding(table, "VIMNMX3", 0x20f, 0x300, regs | guard)
    add_encoding(table, "VIADDMNMX", 0x846, 0x1100, (0xffffffffffff << 16) | (255 << 64) | guard)
    add_encoding(table, "SEL", 0xc08, 0x8000000, (0xffffff << 16) | (3 << 62) | guard)
    for code, flags in ((0x983, 0x8100400), (0x987, 0x8100400), (0x983, 0x100200)):
        op = "STL" if code == 0x987 else "LDL"
        fields = ((0xffff << 24) | (255 << 64)) if op == "STL" else (0xffff << 16)
        if flags & 0x8000000:
            fields |= 255 << 32
        add_encoding(table, op, code, flags, fields | (0xffffff << 40))


def texture_ops(table):
    # Uniform descriptor index and two result register pairs.
    fields = (0xffff << 16) | (255 << 40) | (0xfff << 64)
    add_encoding(table, "TLD", 0x00ff00ff00000f66, 0x81e0000, fields)
    add_encoding(table, "TEX", 0x28ff00ff00000f60, 0x81e0000, fields)
    add_encoding(table, "TEX", 0x28ff000000000f60, 0x89e0000, fields | (255 << 32))
    # Byte-addressed surface instructions carry their boundary mode
    # separately from the dimension and element width.
    for dim in (0, 0x60):
        for mode in (0, 8, 16):
            base = ((dim | mode) << 56) | (255 << 48)
            for kind in (0, 2, 4, 5, 6):
                flags = 0x810a100 | (kind << 9)
                args = (255 << 40) | (255 << 24)
                add_encoding(table, "SULD", base | 0xf99, flags | 0xe0000, args | (255 << 16))
                add_encoding(table, "SUST", base | 0xf9d, flags, args | (255 << 32))


def matrix_ops(table):
    # Register count, pack/unpack and lane layout are orthogonal.
    # 16x32bx2 is a pair of instructions with disjoint half-warp masks.
    for op, code, fields in (("LDTM", 0x9ee, (255 << 16) | (0xffffffff << 32)),
                             ("STTM", 0x9ed, (0xffffffffff << 32))):
        for layout in (0, 1, 2, 3, 64, 65):
            add_encoding(table, op, code, 0x8000000 | layout << 17,
                         fields | (1 << 80) | (7 << 83))
    reg = (0xffffff << 16) | (255 << 64)
    # PTX 8.7 byte fragments. M816 unpacks a padded row. MT1616
    # reads two registers per matrix, unlike the other shapes.
    load = (0xffff << 16) | (0xffffff << 40)
    store = (0xffff << 24) | (0xffffff << 40)
    for count in range(3):
        for uniform in (0, 1 << 27):
            flags = uniform | count << 8
            ld = load | ((255 << 32) if uniform else 0)
            st = store | ((255 << 64) if uniform else 0)
            add_encoding(table, "STSM", 0x844, flags | 0x8800, st)
            for fmt in (0x2800, 0x3000, 0x3800):
                if fmt != 0x3800:
                    add_encoding(table, "LDSM", 0x83b, flags | 0x8000 | fmt, ld)
                if count < 2:
                    add_encoding(table, "LDSM", 0x83b, flags | 0x10000 | fmt, ld)

    # STSM [Ra + URc + disp], Rb uses the same 8x8 fragments as
    # the register-addressed form. URc occupies bits 71:64.
    for count in range(3):
        for transposed in (0, 0x4000):
            add_encoding(table, "STSM", 0x844, 0x8000000 | count << 8 | transposed,
                         ((1 << 48) - 1) << 24)
    add_encoding(table, "DMMA", 0x23f, 0, reg | (1 << 63) | (1 << 72))
    # Sparse IMMA encodes the compressed depth and metadata selector
    # separately. K64 consumes all four metadata lanes.
    for shape in (0x400d00, 0x600500):
        fields = reg | (255 << 40) | (0x45000 << 64)
        add_encoding(table, "IMMA", 0x237, shape, fields | ((1 << 48) if shape == 0x400d00 else 0))
    # Sparse HMMA selects one of four metadata lanes for the short
    # shape, one of two lane pairs for the long shape.
    for short, long in ((0x0a00, 0x4a00), (0x1a00, 0x5a00),   # FP16 -> FP16/FP32
                        (0x41a00, 0x45a00), (0x81200, 0x81a00)):  # BF16, TF32
        fields = reg | (255 << 40)
        add_encoding(table, "HMMA", 0x23c, short, fields | (3 << 48))
        add_encoding(table, "HMMA", 0x23c, long, fields | (1 << 48))
    # PTX 8.7 tcgen05.cp shapes and optional 4/6-bit decompression.
    pair = 1 << 85
    # UTCCP and UTCSHIFT split a TMEM displacement across bits 63:40 and 79:72.
    taddr = (255 << 24) | (0xffffff << 40) | (255 << 72)
    for layout in (0, 2, 3, 32, 33, 34):
        for unpack in (0, 1, 2):
            add_encoding(table, "TMCOPY", 0x9e7, 0x8000000 | layout << 19 | unpack << 16,
                         taddr | (255 << 32) | pair)
    add_encoding(table, "TMSHIFT", 0x9e6, 0x8010000, taddr | pair)
    # Bits 55:48 select a disable-lane mask, a .ws zero-column mask
    # or a pair of scale addresses. URZ omits either kind of mask.
    operands = (15 << 87) | (255 << 64) | (0xffffffff << 24) | pair
    collect_a = (1 << 84) | (1 << 86)  # A_KEEP and A_REUSE
    for op, kind in (("TC_F16", 0), ("TC_I8", 1), ("TC_F8", 3)):
        scale_d = (15 << 75) if op == "TC_F16" else 0
        # ASHIFT requires TMEM A and permits A_REUSE only on last use.
        add_encoding(table, op, 0x9ea, 0x8000400 | kind << 8,
                     operands | (1 << 86) | scale_d)
        for code in (0x5ea, 0x9ea):
            add_encoding(table, op, code, 0x8000000 | kind << 8, operands | collect_a | scale_d)
            # Warp-specialized variants select one of four B collectors.
            add_encoding(table, op, code, 0x8080000 | kind << 8,
                         (operands & ~pair) | (15 << 79))
    # A can reside in shared memory or TMEM in the scaled forms too.
    for code in (0xdea, 0xfea):
        add_encoding(table, "TC_MXF8", code, 0x8000300, operands | collect_a)
    for code in (0x5ea, 0x9ea):
        for op, mode in (("TC_F4", 2), ("TC_MXF4", 3)):
            add_encoding(table, op, mode << 62 | code, 0x8000000, operands | collect_a)


def bulk_transfers(table):
    # Two address operands in uniform registers. Linear transfers and
    # im2col also carry a size or filter offset in the third operand.
    addresses = 0xffff << 24
    three = addresses | (255 << 64)
    paired = 1 << 85
    # The cache-policy register is advisory for both linear and tiled
    # copies. Presence of the register is independent of rank and mode.
    def transfer(op, code, mode, operands=three):
        add_encoding(table, op, code, 0x8000000 | mode, operands)
        add_encoding(table, op, code, 0x8001000 | mode, operands | (255 << 40))

    def tiled_load(mode):
        transfer("NOP", 0x5b8, mode, addresses)  # UTMAPF.L2
        transfer("TMA_LOAD", 0x5b4, mode, addresses | paired)
        transfer("TMA_LOAD", 0x3b4, mode | 0x800, three | paired)  # multicast

    for rank in range(1, 6):
        shape = (rank - 1) << 15
        tiled_load(shape)
        transfer("TMA_STORE", 0x3b5, shape, addresses)
        transfer("TMA_STORE", 0x3b6, shape, addresses | (7 << 87))  # reduction
        if rank == 2:
            tiled_load(shape | 0x100000)  # gather4
            transfer("TMA_STORE", 0x3b5, shape | 0x80000, addresses)  # scatter4
        if rank >= 3:
            # IM2COL, W128 and W pack filter coordinates or width
            # parameters with the multicast mask in a uniform register.
            transfer("TMA_STORE", 0x3b5, shape | 0x40000, addresses)
            for mode in (0x40000, 0x80000, 0xc0000):
                transfer("NOP", 0x3b8, shape | mode, three)
                for multicast in (0, 0x800):
                    transfer("TMA_LOAD", 0x3b4, shape | mode | multicast, three | paired)

    transfer("NOP", 0x3bc, 0, (255 << 24) | (255 << 64))  # UBLKPF.L2
    for mode in (0x200, 0xa00):
        transfer("TMA_LOAD", 0x3ba, mode)
    for mode in (0x400, 0x100400):
        transfer("TMA_STORE", 0x3ba, mode)
    # UBLKCP.S.S and UBLKRED.S.S load into cluster shared memory.
    add_encoding(table, "TMA_LOAD", 0x3ba, 0x8000600, three)
    for kind, ops in ((0, range(8)), (1, range(3)), (2, (0,))):
        for op in ops:
            add_encoding(table, "TMA_LOAD", 0x3bb, 0x8000600 | kind << 17 | op << 23, three)
    for kind in (0, 1, 2, 3, 4, 5, 7, 8):
        ops = (0,)  # FP32 and FP64 add
        if kind < 4:
            ops = (0, 1, 2, 5, 6, 7)
        elif kind in (4, 8):
            ops = (0, 1, 2)  # FP16 and BF16 add, min, max
        for op in ops:
            transfer("TMA_STORE", 0x3bb, 0x400 | kind << 17 | op << 23)


def database_patterns(table, db):
    for op, key, mode in forms():
        if key not in db or mode not in db[key]["mod_groups"]:
            raise SystemExit(f"Missing {key}:{mode}")
        mask, value = pattern(op, db[key]["mod_groups"][mode])
        if op == "PRMT":
            # Modes 1..6 use the same operands as the generic form.
            for selector in range(1, 7):
                add_pattern(table, op, mask, value | (selector << 72))
        if op == "TMA_LOAD" and "MULTICAST" in mode:
            # The no-cache-descriptor form has a zero operand in bits
            # 47:40 and bit 76 clear (ptxas 12.8 multicast::cluster).
            fixed = (255 << 40) | (1 << 76)
            add_pattern(table, op, mask | fixed, value & ~fixed)
        # Width and cache-hint variants observed in the cuBLAS copy kernels.
        if key == "LDG_R_ARI" and mode == "E":
            add_pattern(table, op, mask, (value & ~(7 << 73)) | (2 << 73))
        if key == "LDG_R_ARURI" and mode == "64,E,LTC128B":
            add_pattern(table, op, mask, value & ~(1 << 69))
        if key in ("LDG_R_ARURI", "STG_ARURI_R") and mode in ("E", "64,E,LTC128B"):
            # Uniform base plus a zero-extended scalar offset. The same
            # layout is used by ordinary and strong GPU-scope accesses.
            val = value & ~((1 << 90) | (1 << 69))
            add_pattern(table, op, mask, val)
            if mode == "E":
                add_pattern(table, op, mask, val | (7 << 77))
        # STS.64 also has the ordinary 0x388 register-only form. The
        # measured 64-bit entry used an explicit uniform zero register.
        if key == "STS_ARI_R" and mode == "64":
            base_mask, val = pattern(op, db[key]["mod_groups"][""])
            add_pattern(table, op, base_mask, (val & ~(7 << 73)) | (5 << 73))
        add_pattern(table, op, mask, value)


def integer_ops(table):
    # ISETP and UISETP have identical relation and boolean fields.
    # Reuse one operand layout for each source class instead of enumerating
    # every modifier combination and partially measured predicate mask.
    for op, codes in (("ISETP", (0x20c, 0x80c, 0xc0c)),
                      ("UISETP", (0x28c, 0x88c))):
        for code in codes:
            immediate = (code & 0xe00) == 0x800
            flags = 0x08000000 if op == "UISETP" or code == 0xc0c else 0
            operands = (255 << 24) | ((0xffffffff if immediate else 255) << 32)
            operands |= (0x3ff << 81) | (15 << 68) | (3 << 72) | (7 << 76)
            for logic in (0, 1, 2):
                add_encoding(table, op, code, flags | (logic << 10), operands)

    imm = 0xffffffffffff << 16
    # An immediate or uniform high word swaps the two source slots.
    shift_fields = (255 | 0x11800) << 64
    add_encoding(table, "SHF", 0x419, 0x600, imm | shift_fields)
    add_encoding(table, "SHF", 0xe19, 0x8000600, (0xffffff << 16) | shift_fields)
    for selector in range(7):
        add_encoding(table, "PRMT", 0xc16, 0x8000000 | (selector << 8),
                     (0xffffff << 16) | (255 << 64))
    for op, mode in (("SHF64", 0x1000), ("SHF64", 0x1200), ("SHF64HI", 0x10200)):
        add_encoding(table, op, 0x419, mode, imm | (255 << 64))
    for code in (0x20f, 0xc0f):
        add_encoding(table, "VIMNMX3", code, 0x8000000 if code == 0xc0f else 0,
                     (0xffffff << 16) | (511 << 64) | (15 << 87))
    add_encoding(table, "VIMNMX3", 0x20f, 0x1100,
                 (0xffffff << 16) | (255 << 64) | (15 << 87))
    # Signed VIMNMX.RELU clamps the scalar min/max after comparison.
    add_encoding(table, "VIMNMX", 0x248, 0x7e1100, (0xffffff << 16) | (15 << 87))
    # Packed min/max with both output predicates discarded.
    for code, sources in ((0x248, 0xffffff), (0x848, 0xffffffffffff)):
        add_encoding(table, "VIMNMX", code, 0x7e0200,
                     (sources << 16) | (1 << 72) | (15 << 87))
    add_encoding(table, "VIMNMX3", 0x80f, 0,
                 (0xffffffffffff << 16) | (511 << 64) | (15 << 87))
    add_encoding(table, "UR2UP", 0x884, 0x8000000, (255 << 24) | (255 << 32) | (3 << 76))
    add_encoding(table, "VIADDMNMX", 0x446, 0x900, (0xffffffffffff << 16) | (255 << 64) | (15 << 87))


def control_flow(table):
    # CUDA 12.8 uses BRXU with a sign-extended uniform offset pair.
    add_encoding(table, "BRXU", 0x958, 0xb800000,
                 (0xffff << 16) | (((1 << 48) - 1) << 34))
    add_encoding(table, "JMXU", 0x959, 0xb800000, 255 << 24)
    add_encoding(table, "MASK_GET", 0x18000355, 0, (255 << 16) | (2 << 24))
    add_encoding(table, "MASK_SET", 0x1a000356, 0, (255 << 32) | (1 << 84))
    add_encoding(table, "JOIN_SAVE", 0x355, 0x100000, (255 << 16) | (15 << 24))
    add_encoding(table, "JOIN_RESTORE", 0x356, 0, (15 << 24) | (255 << 32))
    add_encoding(table, "RET_ABS", 0x950, 0x3e00000, 255 << 24)
    add_encoding(table, "CALL_ABS", 0x943, 0x3c00000, (255 << 16) | (((1 << 47) - 1) << 34))


def synchronization(table):
    # SYNCS.ARRIVE.TRANS64. A1TR, A1T0 and ART0 can return
    # the pre-arrival state. A0T1/A0TR/A0TX are reduction-only.
    for mode in range(6):
        flags = 0x8000000 | (mode << 20)
        if mode in (2, 3, 4):
            flags |= 0x400
        controls = 0x800 if flags & 0x400 else 0xc00
        add_encoding(table, "ARRIVE", 0x9a7, flags,
                     ((1 << 48) - 1) << 16 | ((controls | 255) << 64))
    add_encoding(table, "FENCE", 0xff0009b1, 0x8000000, 255 << 64)  # SYNCS.CCTL.IV
    # cp.async.mbarrier.arrive{.noinc} credits a transaction or an arrival.
    for mode in (0x1a00, 0x2a00):
        add_encoding(table, "COPY_ARRIVE", 0x9b0, 0x8000000 | mode,
                     (255 << 24) | (0xffffff << 40) | (255 << 64))
    # CCTL.E.RML2 invalidates data cache lines. The functional model
    # has no L2 data cache and orders cache control with outstanding copies.
    add_encoding(table, "FENCE", 0x98f, 0x5800100, ((1 << 40) - 1) << 24)
    add_encoding(table, "FENCE", 0xff00000391, 0x400000, 0)  # CCTLT.IVALL
    add_encoding(table, "FENCE", 0x992, 0xd000, 0)  # MEMBAR.ALL.VC


def warp_ops(table):
    # VOTE and VOTEU produce a ballot and a predicate independently.
    # RZ and PT discard the corresponding results.
    for op, code in (("VOTE", 0x806), ("VOTEU", 0x886)):
        for mode in range(3):  # ALL, ANY, EQ
            add_encoding(table, op, code, mode << 8, (255 << 16) | (7 << 81) | (15 << 87))
    # BAR encodes the ID and arrival count independently as registers
    # or immediates. With two register operands they share one packed word.
    # ptxas also emits these forms for all three RED operations.
    for code in (0x31d, 0x51d, 0x91d, 0xb1d):
        operands = 0
        if code != 0xb1d:
            operands |= 255 << 32
        if code & 0x800:
            operands |= 15 << 54
        if code in (0x51d, 0xb1d):
            operands |= 0xfff << 42
        for op, bits in (("BAR", 0x10000), ("BAR_ARV", 0x2000),
                         ("BAR_POPC", 0x14000), ("BAR_AND", 0x14400), ("BAR_OR", 0x14800)):
            predicate = (15 << 87) if bits & 0x4000 else 0
            add_encoding(table, op, code, bits, operands | predicate)


def other_encodings(table):
    # Additional Blackwell encodings verified against nvdisasm.
    for op, lo, hi, operands in (
        ("NOP", 0x877, 0, 0),  # ACQSHMINIT
        ("NOP", 0x91b, 0x3800000, 0),  # ENDCOLLECTIVE
        ("BMOV_FROM", 0x1e000355, 0, (255 << 16) | (1 << 24)),
        ("BMOV_TO", 0x357, 0, 255 << 32),
        ("BMOV_TO", 0xd57, 0x8000000, 255 << 32),
        ("LEPC", 0x34e, 0, 255 << 16),
        ("LEPC", 0x94e, 0, (255 << 16) | (0xffffffff << 24)),
        ("NOP", 0x801, 0x3800000, 0xffffffff << 32),
        ("USHF64HI", 0x499, 0x8010200, ((1 << 56) - 1) << 16),
        ("TMALLOC", 0x5e3, 0x8200000, (7 << 81) | (255 << 32) | (255 << 16)),
    ):
        add_encoding(table, op, lo, hi, operands)


def write_decoder(table):
    lines = ["/* Generated by gen-sass.py from blackwell-isa sm100a.json.",
             " * Copyright (c) 2026. MIT license, see LICENSE.sass. */",
             "#ifndef AEMU_SM100_OPCODES", "#define AEMU_SM100_OPCODES",
             "typedef enum SassOp {", "    OP_INVALID,"]
    names = sorted({op for rows in table.values() for op in rows.values()})
    lines.extend("    OP_" + op + "," for op in names)
    lines += ["    OP_COUNT,", "} SassOp;", "#endif"]
    Path(__file__).with_name("opcodes.inc").write_text("\n".join(lines) + "\n")
    lines = lines[:2] + ['#include "opcodes.inc"', "", "#ifdef CONFIG_STAT",
              "const char *b200_opcode_name(unsigned op)", "{",
              '    static const char *const names[] = { "INVALID",']
    for i in range(0, len(names), 6):
        lines.append("        " + ", ".join('"' + n + '"' for n in names[i:i + 6]) + ",")
    lines += ["    };", "    _Static_assert((unsigned)OP_COUNT <= SASS_COUNTERS, \"SASS counters\");",
              "    return op < OP_COUNT ? names[op] : NULL;", "}", "#endif", "",
              "static SassOp decode(uint64_t lo, uint64_t hi)", "{",
              "    switch (lo & 0xfff) {"]
    word = (1 << 64) - 1
    for code, rows in sorted(table.items()):
        lines.append(f"    case 0x{code:03x}:")
        for (mask, val), op in sorted(rows.items(), key=lambda t: -bin(t[0][0]).count("1")):
            lines += [f"        if ((lo & 0x{mask & word:016x}ULL) == 0x{val & word:016x}ULL &&",
                      f"            (hi & 0x{mask >> 64:016x}ULL) == 0x{val >> 64:016x}ULL) return OP_{op};"]
        lines.append("        break;")
    lines += ["    }", "    return OP_INVALID;", "}"]
    Path(__file__).with_name("decode.inc").write_text("\n".join(lines) + "\n")


def main():
    source = Path(sys.argv[1]).read_bytes()
    if hashlib.sha256(source).hexdigest() != SHA256:
        raise SystemExit("Expected the pinned SM100a database (see README.md)")
    db = json.loads(source)["instructions"]
    table = {}
    database_patterns(table, db)
    integer_ops(table)
    paired_arithmetic(table)
    control_flow(table)
    synchronization(table)
    quad_arithmetic(table)
    mixed_arithmetic(table)
    matrix_ops(table)
    half_arithmetic(table)
    half_comparisons(table)
    convolution_ops(table)
    texture_ops(table)
    bulk_transfers(table)
    conversions(table)
    global_memory(table)
    atomic_forms(table)
    warp_ops(table)
    other_encodings(table)
    write_decoder(table)


if __name__ == "__main__":
    main()
