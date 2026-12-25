#include "classify.h"

/* Decoding follows the A64 top-level encoding table in the Arm ARM:
   bits 28..25 pick the group, then each group is narrowed by mask and value.

   Copied words run on the host's CPU as they are, so only encodings that the guest's ID
   registers (sysreg.c) advertise are copied. Everything else is undefined to the guest:
   the host may lack it, or have it with registers hv_gpr_fields does not know. */

static HvInsnKind classify_hint(uint32_t insn) {
    /* HINT #imm: CRm in 11..8, op2 in 7..5. */
    uint32_t crm = (insn >> 8) & 0xf;
    uint32_t op2 = (insn >> 5) & 0x7;
    uint32_t imm = (crm << 3) | op2;
    switch (imm) {
    case 2:  /* WFE */
    case 3:  /* WFI */
        return HV_INSN_WAIT;
    case 7:  /* XPACLRI */
    case 8: case 10: case 12: case 14:   /* PACIA1716, PACIB1716, AUTIA1716, AUTIB1716 */
    case 24: case 25: case 26: case 27:  /* PACIAZ, PACIASP, PACIBZ, PACIBSP */
    case 28: case 29: case 30: case 31:  /* AUTIAZ, AUTIASP, AUTIBZ, AUTIBSP */
        return HV_INSN_PAC;
    default:
        /* NOP, YIELD, SEV, SEVL, ESB, PSB, CSDB, BTI and unallocated hints run as NOPs. */
        return HV_INSN_COPY;
    }
}

static HvInsnKind classify_system(uint32_t insn) {
    uint32_t l = (insn >> 21) & 1;
    uint32_t op0 = (insn >> 19) & 3;
    uint32_t op1 = (insn >> 16) & 7;
    uint32_t crn = (insn >> 12) & 0xf;

    if (op0 == 0) {
        if (l == 0 && crn == 2 && op1 == 3 && (insn & 0x1f) == 0x1f) return classify_hint(insn);
        if (l == 0 && crn == 3 && op1 == 3 && (insn & 0x1f) == 0x1f) {
            uint32_t op2 = (insn >> 5) & 7;
            if (op2 == 7) return ((insn >> 8) & 0xf) == 0 ? HV_INSN_BARRIER : HV_INSN_UNDEFINED; /* SB */
            /* CLREX, DSB, DMB, ISB; the DSB nXS forms (op2 1) are not advertised. */
            return op2 == 2 || (op2 >= 4 && op2 <= 6) ? HV_INSN_BARRIER : HV_INSN_UNDEFINED;
        }
        if (l == 0 && crn == 4) return HV_INSN_SYSREG; /* MSR (immediate) to PSTATE */
        return HV_INSN_UNDEFINED; /* WFET, WFIT (CRn 1) among them: not advertised */
    }
    if (op0 == 1) return HV_INSN_SYS;     /* SYS, SYSL */
    return HV_INSN_SYSREG;                /* MRS, MSR (register) */
}

static HvInsnKind classify_branch_group(uint32_t insn) {
    if ((insn & 0x7c000000) == 0x14000000) return HV_INSN_BRANCH;   /* B, BL */
    if ((insn & 0x7e000000) == 0x34000000) return HV_INSN_BRANCH;   /* CBZ, CBNZ */
    if ((insn & 0x7e000000) == 0x36000000) return HV_INSN_BRANCH;   /* TBZ, TBNZ */
    if ((insn & 0xff000000) == 0x54000000) return HV_INSN_BRANCH;   /* B.cond, BC.cond */
    if ((insn & 0xff000000) == 0xd4000000) return HV_INSN_EXCEPTION;
    if ((insn & 0xffc00000) == 0xd5000000) return classify_system(insn);
    if ((insn & 0xfe000000) == 0xd6000000) {
        uint32_t opc = (insn >> 21) & 0xf;
        if (opc == 4) return HV_INSN_ERET;                          /* ERET, ERETAA, ERETAB */
        if (opc == 5) return HV_INSN_UNDEFINED;                     /* DRPS: not at EL0/EL1 */
        return HV_INSN_BRANCH_REG;                                  /* BR, BLR, RET and PAC forms */
    }
    return HV_INSN_UNDEFINED;
}

static HvInsnKind classify_memory(uint32_t insn) {
    /* Load register (literal): bits 29..27 = 011, bit 24 = 0. */
    if ((insn & 0x3b000000) == 0x18000000) {
        uint32_t opc = insn >> 30;
        uint32_t v = (insn >> 26) & 1;
        if (opc == 3 && v == 0) return HV_INSN_PREFETCH;            /* PRFM (literal) */
        return HV_INSN_LOAD_LITERAL;
    }
    /* PRFM (immediate) and PRFM (register), PRFUM: size=11, V=0, opc=10. */
    if ((insn & 0xffc00000) == 0xf9800000) return HV_INSN_PREFETCH;            /* PRFM (unsigned offset) */
    if ((insn & 0xffe00c00) == 0xf8a00800) return HV_INSN_PREFETCH;            /* PRFM (register) */
    if ((insn & 0xffe00c00) == 0xf8800000) return HV_INSN_PREFETCH;            /* PRFUM */
    return HV_INSN_MEMORY;
}

/* 1 if the immediate of a logical instruction (N, immr, imms) means anything. */
static int logical_imm_ok(uint32_t insn) {
    uint32_t sf = insn >> 31, n = (insn >> 22) & 1, imms = (insn >> 10) & 0x3f;
    if (n && !sf) return 0;
    if (n) return imms != 63;
    uint32_t size = 32; /* the element: 32 for 0xxxxx, 16 for 10xxxx, down to 2 for 11110x */
    while (size > 1 && (imms & size)) size >>= 1;
    return size > 1 && (imms & (size - 1)) != size - 1;
}

static int dp_immediate_ok(uint32_t insn) {
    uint32_t sf = insn >> 31, opc = (insn >> 29) & 3, n = (insn >> 22) & 1;
    switch ((insn >> 23) & 7) {
    case 2: return 1;                                          /* add/sub */
    case 4: return logical_imm_ok(insn);
    case 5: return opc != 1 && (sf || !n);                     /* move wide: bit 22 is the shift's top bit */
    case 6: return opc != 3 && n == sf && (sf || !(insn & (1u << 21 | 1u << 15))); /* bitfield */
    case 7: return opc == 0 && !((insn >> 21) & 1) && n == sf && (sf || !((insn >> 15) & 1)); /* extract */
    default: return 0; /* 3: ADDG, SUBG, MAX and MIN (immediate); 0 and 1 are ADR and ADRP */
    }
}

static HvInsnKind classify_dp_register(uint32_t insn) {
    uint32_t sf = insn >> 31, s = (insn >> 29) & 1, op2 = (insn >> 21) & 0xf, opcode = (insn >> 10) & 0x3f;
    int ok = 0;
    if (!((insn >> 28) & 1)) {
        if ((op2 & 9) == 9) ok = !(op2 & 6) && ((insn >> 10) & 7) <= 4; /* add/sub (extended register) */
        else ok = (sf || opcode < 32) && !((op2 & 8) && (op2 & 6) == 6); /* logical, add/sub (shifted register) */
        return ok ? HV_INSN_COPY : HV_INSN_UNDEFINED;
    }
    switch (op2) {
    case 0:                                                    /* ADC, SBC; RMIF; SETF8, SETF16 */
        ok = opcode == 0 || (insn & 0xffe07c10) == 0xba000400 || (insn & 0xffffbc1f) == 0x3a00080d;
        break;
    case 2:                                                    /* CCMN, CCMP */
        ok = s && !(insn & (1u << 10 | 1u << 4));
        break;
    case 4:                                                    /* CSEL and friends */
        ok = !s && !((insn >> 11) & 1);
        break;
    case 6:
        if (s) break;
        if ((insn >> 30) & 1) { /* 1 source; opcode2 is in Rm */
            uint32_t opcode2 = (insn >> 16) & 0x1f;
            if (opcode2 == 0) ok = sf ? opcode < 6 : opcode < 6 && opcode != 3; /* RBIT, REV*, CLZ, CLS */
            /* PAC*, AUT*, XPAC*: those without a modifier have 31 for Rn */
            if (opcode2 == 1 && sf && (opcode < 8 || (opcode < 18 && ((insn >> 5) & 0x1f) == 31))) return HV_INSN_PAC;
        } else { /* 2 source */
            if (sf && opcode == 12) return HV_INSN_PAC;        /* PACGA */
            ok = opcode == 2 || opcode == 3 || (opcode >= 8 && opcode < 12) || /* UDIV, SDIV, shifts */
                 (opcode >= 16 && opcode < 24 && ((opcode & 3) == 3) == sf);   /* CRC32 */
        }
        break;
    default:
        if (op2 & 8) { /* 3 source: MADD, SMADDL, UMADDL, SMULH, UMULH and their MSUB forms */
            uint32_t op31 = op2 & 7, o0 = (insn >> 15) & 1;
            ok = !((insn >> 29) & 3) && (op31 == 0 || (sf && (op31 == 1 || op31 == 5 || ((op31 == 2 || op31 == 6) && !o0))));
        }
        break;
    }
    return ok ? HV_INSN_COPY : HV_INSN_UNDEFINED;
}

/* SIMD tables: [U][opcode], a bit for each size (bits 23..22) that exists. For the floating-point
   opcodes the size is a:sz, where a picks one of two instructions. */
static const uint8_t vec_same[2][32] = {
    {7, 15, 7, 15, 7, 15, 15, 15, 15, 15, 15, 15, 7, 7, 7, 7, 15, 15, 7, 7, 7, 7, 6, 15, 15, 15, 15, 3, 3, 5, 15, 15},
    {7, 15, 7, 15, 7, 15, 15, 15, 15, 15, 15, 15, 7, 7, 7, 7, 15, 15, 7, 1, 7, 7, 6, 0, 15, 5, 15, 3, 15, 15, 15, 3},
};
static const uint8_t sca_same[2][32] = {
    {0, 15, 0, 0, 0, 15, 8, 8, 8, 15, 8, 15, 0, 0, 0, 0, 8, 8, 0, 0, 0, 0, 6, 0, 0, 0, 0, 3, 3, 0, 0, 15},
    {0, 15, 0, 0, 0, 15, 8, 8, 8, 15, 8, 15, 0, 0, 0, 0, 8, 8, 0, 0, 0, 0, 6, 0, 0, 0, 12, 0, 15, 15, 0, 0},
};
static const uint8_t vec_misc[2][32] = {
    {7, 1, 7, 15, 7, 1, 7, 15, 15, 15, 15, 15, 12, 12, 12, 12, 0, 0, 7, 0, 7, 0, 3, 3, 15, 15, 15, 15, 7, 15, 3, 3},
    {3, 0, 7, 15, 7, 3, 7, 15, 15, 15, 0, 15, 12, 12, 0, 12, 0, 0, 7, 7, 7, 0, 2, 0, 3, 15, 15, 15, 7, 15, 3, 15},
};
static const uint8_t sca_misc[2][32] = {
    {0, 0, 0, 15, 0, 0, 0, 15, 8, 8, 8, 8, 12, 12, 12, 0, 0, 0, 0, 0, 7, 0, 0, 0, 0, 0, 15, 15, 3, 15, 0, 12},
    {0, 0, 0, 15, 0, 0, 0, 15, 8, 8, 0, 8, 12, 12, 0, 0, 0, 0, 7, 0, 7, 0, 2, 0, 0, 0, 15, 15, 3, 15, 0, 0},
};

/* Scalar floating point: bits 30 and 28 are 0 and 1. */
static int scalar_fp_ok(uint32_t insn) {
    uint32_t sf = insn >> 31, type = (insn >> 22) & 3, rmode = (insn >> 19) & 3, opcode = (insn >> 16) & 7;
    if ((insn >> 29) & 1) return 0;
    if ((insn >> 24) & 1) return !sf && type != 2;             /* FMADD and friends */
    if (!((insn >> 21) & 1))                                   /* to and from fixed point */
        return type != 2 && (sf || ((insn >> 15) & 1)) && ((rmode == 0 && (opcode == 2 || opcode == 3)) || (rmode == 3 && opcode < 2));
    if (((insn >> 10) & 0x3f) == 0) {                          /* to and from integer */
        if (opcode < 6) return type != 2 && (opcode < 2 || rmode == 0);
        if (rmode == 0) return type == 3 || type == sf;        /* FMOV */
        if (rmode == 1) return sf && type == 2;                /* FMOV of the top half */
        return rmode == 3 && opcode == 6 && !sf && type == 1;  /* FJCVTZS */
    }
    if (sf || type == 2) return 0;
    switch ((insn >> 10) & 3) {
    case 1: case 3: return 1;                                  /* FCCMP, FCSEL */
    case 2: return ((insn >> 12) & 0xf) <= 8;                  /* 2 source */
    }
    if ((insn >> 12) & 1) return ((insn >> 5) & 0x1f) == 0;    /* FMOV (immediate) */
    if ((insn >> 13) & 1) return ((insn >> 14) & 3) == 0 && (insn & 7) == 0; /* FCMP */
    /* 1 source: FMOV FABS FNEG FSQRT, FCVT to S D H (4 5 7), FRINT*, FRINT32*, FRINT64* */
    static const uint32_t ops[4] = {0x000fdfaf, 0x000fdf9f, 0, 0x0000df3f};
    uint32_t op = (insn >> 15) & 0x3f;
    return ((insn >> 14) & 1) && op < 32 && ((ops[type] >> op) & 1);
}

/* By element: scalar and vector forms. */
static int simd_indexed_ok(uint32_t insn, uint32_t u, uint32_t size, int scalar, uint32_t q) {
    uint32_t op = (insn >> 12) & 0xf;
    int mid = size == 1 || size == 2;
    if (op == 9 || (!u && (op == 1 || op == 5)))               /* FMUL, FMULX, FMLA, FMLS */
        return size == 0 || size == 2 || (size == 3 && q && !((insn >> 21) & 1));
    if (scalar) return mid && ((u ? 0xa000u : 0x3888u) >> op & 1);
    if (op == 14) return size == 2;                            /* SDOT, UDOT */
    if (u ? op == 8 || op == 12 : op == 0 || op == 4) return size == 2; /* FMLAL, FMLSL and the 2 forms */
    if (u && (op & 9) == 1)                                    /* FCMLA */
        return (size == 1 && (q || !((insn >> 11) & 1))) || (size == 2 && q && !((insn >> 21) & 1));
    return mid && ((u ? 0xa455u : 0x3dccu) >> op & 1);
}

static int simd_shift_ok(uint32_t insn, uint32_t u, int scalar, uint32_t q) {
    uint32_t immh = (insn >> 19) & 0xf, op = (insn >> 11) & 0x1f;
    if (op == 0x1c || op == 0x1f) return immh >= 2 && (immh < 8 || q); /* to and from fixed point */
    if (op >= 0x10) return immh < 8 && ((scalar ? (u ? 0xfu : 0xcu) : 0x1fu) >> (op - 0x10) & 1); /* narrow, long */
    if (!((u ? 0x5555u : 0x4455u) >> op & 1)) return 0;
    if (scalar) return immh >= 8 || op >= 12;
    return immh < 8 || q;
}

static int simd_ok(uint32_t insn) {
    uint32_t q = (insn >> 30) & 1, u = (insn >> 29) & 1, size = (insn >> 22) & 3;
    int scalar = (insn >> 28) & 1; /* then bit 30 is set, and no form needs q to be 0 */
    if (insn >> 31) { /* SHA512*, RAX1; EOR3, BCAX; XAR */
        return (insn & 0xffe0f000) == 0xce608000 || (insn & 0xfffffc00) == 0xcec08000 || (insn & 0xffc08000) == 0xce000000 ||
               (insn & 0xffe00000) == 0xce800000;
    }
    if ((insn >> 24) & 1) {
        if (!((insn >> 10) & 1)) return simd_indexed_ok(insn, u, size, scalar, q);
        if ((insn >> 23) & 1) return 0;
        if ((insn >> 19) & 0xf) return simd_shift_ok(insn, u, scalar, q);
        uint32_t cmode = (insn >> 12) & 0xf; /* modified immediate */
        if (scalar) return 0;
        if ((insn >> 11) & 1) return !u && cmode == 15;
        return !(u && cmode == 15) || q;
    }
    if ((insn & 0xffffcc00) == 0x4e284800) return 1;                            /* AES */
    if ((insn & 0xffe08c00) == 0x5e000000) return ((insn >> 12) & 7) != 7;      /* SHA1, SHA256 */
    if ((insn & 0xffffcc00) == 0x5e280800) return ((insn >> 12) & 3) != 3;

    if (!((insn >> 21) & 1)) {
        uint32_t b15 = (insn >> 15) & 1, op = (insn >> 11) & 0xf;
        if (!((insn >> 10) & 1)) {
            if (scalar || b15) return 0;
            if (u) return size == 0 && (q || !((insn >> 14) & 1));             /* EXT */
            if (!((insn >> 11) & 1)) return size == 0;                          /* TBL, TBX */
            return ((insn >> 12) & 3) != 0 && (size != 3 || q);                 /* UZP, TRN, ZIP */
        }
        if (b15) { /* SQRDMLAH, SQRDMLSH; SDOT, UDOT; FCMLA, FCADD */
            if (op < 2) return u && (size == 1 || size == 2);
            if (scalar) return 0;
            if (op == 2) return size == 2;
            return u && (op >> 2 == 2 || op == 12 || op == 14) && size && (size != 3 || q);
        }
        if (size == 0) { /* copies between elements and registers */
            uint32_t imm5 = (insn >> 16) & 0x1f;
            if (!(imm5 & 0xf)) return 0;
            if (scalar) return !u && op == 0;
            if (u) return q;
            switch (op) {
            case 0: case 1: return (imm5 & 7) || q;                             /* DUP */
            case 3: return q;                                                   /* INS */
            case 5: return (imm5 & 3) || (q && (imm5 & 4));                     /* SMOV */
            case 7: return q ? (imm5 & 0xf) == 8 : (imm5 & 7) != 0;             /* UMOV */
            }
            return 0;
        }
        /* Half precision, three registers: as single and double, whose size is a:1 here. */
        return (size & 1) == 1 && op < 8 && ((scalar ? sca_same : vec_same)[u][0x18 | op] >> size & 1);
    }

    if ((insn >> 10) & 1) { /* three registers of one type */
        uint32_t op = (insn >> 11) & 0x1f;
        if (!((scalar ? sca_same : vec_same)[u][op] >> size & 1)) return 0;
        return q || op == 3 || (op >= 0x18 ? !(size & 1) : size != 3);
    }
    if (!((insn >> 11) & 1)) { /* three registers of different types */
        uint32_t op = (insn >> 12) & 0xf;
        if (op == 9 || op == 11 || op == 13) return !u && (size == 1 || size == 2);
        if (scalar) return 0;
        if (op == 14) return !u && (size == 0 || size == 3);                    /* PMULL */
        return op != 15 && size != 3;
    }
    uint32_t op = (insn >> 12) & 0x1f;
    const uint8_t *misc = (scalar ? sca_misc : vec_misc)[u];
    switch ((insn >> 17) & 0xf) {
    case 0: /* two registers */
        if (!(misc[op] >> size & 1)) return 0;
        return q || (op >= 0x18 || (op >= 12 && op < 16) ? !(size & 1) : op >= 12 || size != 3);
    case 12: /* half precision: as single and double, but for the conversions between them and FRINT32, FRINT64 */
        if (!(size & 1) || op < 12 || (op >= 0x10 && op < 0x18) || op == 0x1e || (op == 0x1f && size == 1)) return 0;
        return misc[op] >> size & 1;
    case 8:
        if (scalar) { /* pairwise */
            if (op == 0x1b) return !u && size == 3;                             /* ADDP */
            return op == 13 ? !(size & 2) && (u || !size) : (op == 12 || op == 15) && (u || !(size & 1)); /* FADDP, FMAX*P, FMIN*P */
        }
        if (op == 12 || op == 15) return !(size & 1) && (!u || q);              /* FMAX*V, FMIN*V */
        return (op == 3 || op == 10 || op == 0x1a || (op == 0x1b && !u)) && (size < 2 || (size == 2 && q));
    }
    return 0;
}

HvInsnKind hv_classify(uint32_t insn) {
    uint32_t op0 = (insn >> 25) & 0xf;
    /* 00xx: UDF and SME (0000), SVE (0010), unallocated. None are exposed to the guest. */
    if ((op0 & 0xc) == 0x0) return HV_INSN_UNDEFINED;
    if ((op0 & 0xe) == 0x8) {                   /* 100x: data processing, immediate */
        if ((insn & 0x1f000000) == 0x10000000) return HV_INSN_PCREL;
        return dp_immediate_ok(insn) ? HV_INSN_COPY : HV_INSN_UNDEFINED;
    }
    if ((op0 & 0xe) == 0xa) return classify_branch_group(insn); /* 101x */
    if ((op0 & 0x5) == 0x4) return classify_memory(insn);       /* x1x0 */
    if ((op0 & 0x7) == 0x5) return classify_dp_register(insn);  /* x101 */
    if ((op0 & 0x7) == 0x7) {                                   /* x111: SIMD and FP */
        int scalar_fp = (insn & 0x50000000) == 0x10000000;
        return (scalar_fp ? scalar_fp_ok(insn) : simd_ok(insn)) ? HV_INSN_COPY : HV_INSN_UNDEFINED;
    }
    return HV_INSN_UNDEFINED;
}

const char *hv_insn_kind_name(HvInsnKind kind) {
    switch (kind) {
    case HV_INSN_COPY: return "copy";
    case HV_INSN_PCREL: return "pcrel";
    case HV_INSN_BRANCH: return "branch";
    case HV_INSN_BRANCH_REG: return "branch-reg";
    case HV_INSN_ERET: return "eret";
    case HV_INSN_LOAD_LITERAL: return "load-literal";
    case HV_INSN_MEMORY: return "memory";
    case HV_INSN_PREFETCH: return "prefetch";
    case HV_INSN_EXCEPTION: return "exception";
    case HV_INSN_SYSREG: return "sysreg";
    case HV_INSN_SYS: return "sys";
    case HV_INSN_BARRIER: return "barrier";
    case HV_INSN_WAIT: return "wait";
    case HV_INSN_PAC: return "pac";
    case HV_INSN_UNDEFINED: return "undefined";
    }
    return "?";
}
