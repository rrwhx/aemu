/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Build against Intel XED to list the AVX-512 forms required by x86-64-v4. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xed/xed-interface.h>

static uint32_t v4_avx512_features(xed_isa_set_enum_t isa) {
    const uint32_t v4 = (1u << 16) | (1u << 17) | (1u << 28) | (1u << 30) | (1u << 31);
    for (unsigned i = 0; i < XED_MAX_CPUID_GROUPS_PER_ISA_SET; i++) {
        xed_cpuid_group_enum_t group = xed_get_cpuid_group_enum_for_isa_set(isa, i);
        if (group == XED_CPUID_GROUP_INVALID) {
            break;
        }
        uint32_t features = 0;
        bool supported = true;
        for (unsigned j = 0; j < XED_MAX_CPUID_RECS_PER_GROUP; j++) {
            xed_cpuid_rec_enum_t entry = xed_get_cpuid_rec_enum_for_group(group, j);
            if (entry == XED_CPUID_REC_INVALID) {
                break;
            }
            xed_cpuid_rec_t record;
            if (!xed_get_cpuid_rec(entry, &record) || record.leaf != 7 || record.subleaf ||
                record.reg != XED_REG_EBX || record.bit_start != record.bit_end ||
                record.value != 1 || record.bit_start >= 32 || !(v4 & (1u << record.bit_start))) {
                supported = false;
                break;
            }
            features |= 1u << record.bit_start;
        }
        if (supported && features) {
            return features;
        }
    }
    return 0;
}

static bool print_form(xed_iform_enum_t form, bool all) {
    xed_isa_set_enum_t isa = xed_iform_to_isa_set(form);
    uint32_t features = v4_avx512_features(isa);
    if (!all && !features) {
        return false;
    }
    printf("%s\t%s\t%s\t%08x\n", xed_iclass_enum_t2str(xed_iform_to_iclass(form)),
           xed_iform_enum_t2str(form), xed_isa_set_enum_t2str(isa), features);
    return true;
}

static int decode_records(const char* path, bool all) {
    FILE* stream = fopen(path, "rb");
    if (!stream) {
        perror(path);
        return 1;
    }
    xed_state_t state;
    xed_state_init2(&state, XED_MACHINE_MODE_LONG_64, XED_ADDRESS_WIDTH_64b);
    int size, status = 0;
    unsigned record = 0;
    while ((size = fgetc(stream)) != EOF) {
        xed_uint8_t bytes[15];
        xed_decoded_inst_t decoded;
        xed_decoded_inst_zero_set_mode(&decoded, &state);
        record++;
        if (size < 1 || size > (int)sizeof(bytes) || fread(bytes, 1, size, stream) != (size_t)size ||
            xed_decode(&decoded, bytes, size) != XED_ERROR_NONE ||
            xed_decoded_inst_get_length(&decoded) != (unsigned)size ||
            !print_form(xed_decoded_inst_get_iform_enum(&decoded), all)) {
            fprintf(stderr, "%s: record %u is outside the selected instruction inventory\n", path, record);
            status = 1;
            break;
        }
    }
    status |= ferror(stream) || !record;
    fclose(stream);
    return status;
}

int main(int argc, char** argv) {
    bool all = argc > 1 && !strcmp(argv[1], "--all");
    int first = all ? 2 : 1;
    if (argc > first + 1) {
        fprintf(stderr, "usage: avx512-forms [--all] [instruction-records.bin]\n");
        return 2;
    }
    xed_tables_init();
    puts("instruction\tform\tisa-set\tcpuid.7.0.ebx");
    if (argc > first) {
        return decode_records(argv[first], all);
    }
    for (xed_iform_enum_t form = XED_IFORM_INVALID + 1; form < xed_iform_enum_t_last(); form++) {
        print_form(form, all);
    }
    return 0;
}
