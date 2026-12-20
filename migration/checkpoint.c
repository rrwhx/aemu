#define _FILE_OFFSET_BITS 64
#include "qemu/osdep.h"
#include "migration/checkpoint.h"

#ifndef CONFIG_USER_ONLY
#include "exec/exec-events.h"
#include "exec/target.h"
#include "exec/interp-runtime.h"
#include "qemu/units.h"

#include <fcntl.h>

#define CHECKPOINT_PAGE_SIZE SZ_4K
static const char checkpoint_magic[8] = "AEMUCP42";
static const char checkpoint_file[] = "checkpoint.bin";
static const uint8_t zero_page[CHECKPOINT_PAGE_SIZE];

typedef struct CheckpointHeader {
    uint64_t ram_size;
    IcountConfig icount;
    const char* model;
    char machine[32];
} CheckpointHeader;

static int close_stream(FILE* stream, int status) {
    if (!status && ferror(stream)) {
        status = -EIO;
    }
    if (fclose(stream) < 0 && !status) {
        status = -errno;
    }
    return status;
}

static int checkpoint_header(FILE* stream, CheckpointHeader* header, bool save) {
    char magic[sizeof(checkpoint_magic)];
    memcpy(magic, checkpoint_magic, sizeof(magic));
    CKPT_BYTES(magic);
    if (memcmp(magic, checkpoint_magic, sizeof(magic))) {
        return -EPROTONOSUPPORT;
    }
    uint64_t arch = interp_target.elf.machine;
    CKPT_FIELD(arch);
    if (arch != interp_target.elf.machine) {
        return -EINVAL;
    }
    CKPT_FIELD(header->ram_size);
    CKPT_FIELD(header->icount.enabled);
    CKPT_FIELD(header->icount.shift);
    CKPT_FIELD(header->icount.sleep);

    /* Resolve the stable model name before allocating RAM or realizing devices. */
    char name[64];
    if (save) {
        if (strlen(header->model) >= sizeof(name)) {
            return -ENAMETOOLONG;
        }
        strcpy(name, header->model);
    }
    int status = checkpoint_string(stream, save, name, sizeof(name));
    if (status) {
        return status;
    }
    if (!save) {
        const InterpCPUModel* model = interp_cpu_find_model(name, strlen(name));
        if (!model) {
            return -EXDEV;
        }
        header->model = model->name;
    }
    status = checkpoint_string(stream, save, header->machine, sizeof(header->machine));
    if (status) {
        return status;
    }
    if (header->icount.shift > ICOUNT_MAX_SHIFT ||
        (!header->icount.enabled && (header->icount.shift || header->icount.sleep))) {
        return -EINVAL;
    }
    if (!header->ram_size || header->ram_size > SIZE_MAX - SZ_2G ||
        header->ram_size % CHECKPOINT_PAGE_SIZE) {
        return -EINVAL;
    }
    return 0;
}

static uint64_t page_xor(const uint8_t* page) {
    uint64_t sum = 0;
    for (size_t i = 0; i < CHECKPOINT_PAGE_SIZE; i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, page + i, sizeof(word));
        sum ^= le64toh(word);
    }
    return sum;
}

/* Encode the size, layout and checksum as little-endian words. */
static int checkpoint_words(FILE* stream, const uint64_t* words, size_t count, bool save) {
    for (size_t i = 0; i < count; i++) {
        uint64_t word = words[i];
        int status = checkpoint_u64(stream, save, &word);
        if (status) {
            return status;
        }
        if (word != words[i]) {
            return -EINVAL;
        }
    }
    return 0;
}

static int checkpoint_layout(FILE* stream, MachineState* machine, bool save) {
    const uint64_t range_count = machine->address_space.region_count;
    int status = checkpoint_words(stream, &range_count, 1, save);
    if (status) {
        return status;
    }

    for (unsigned i = 0; i < range_count; i++) {
        const MemoryRegion* r = &machine->address_space.regions[i];
        const uint64_t bounds[] = {r->base, r->size, r->kind};
        if (!r->size || r->size % CHECKPOINT_PAGE_SIZE) {
            return -EINVAL;
        }
        status = checkpoint_words(stream, bounds, ARRAY_SIZE(bounds), save);
        if (status) {
            return status;
        }
    }
    return 0;
}

static int checkpoint_memory(FILE* stream, MachineState* machine, bool save) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < machine->address_space.region_count; i++) {
        const MemoryRegion* range = &machine->address_space.regions[i];
        uint8_t* backing = (uint8_t*)machine->address_space.backing + range->offset;
        if (!save) {
            /* Restore the sparse image over demand-zero pages. This also
             * clears any memory that the machine initialized before load. */
            int status = machine_discard_region(machine, range);
            if (status) {
                return status;
            }
        }
        for (uint64_t offset = 0; offset < range->size; offset += CHECKPOINT_PAGE_SIZE) {
            uint8_t* page = backing + offset;
            int present;
            if (save) {
                present = memcmp(page, zero_page, CHECKPOINT_PAGE_SIZE) != 0;
                if (fputc(present, stream) == EOF ||
                    (present && checkpoint_bytes(stream, true, page, CHECKPOINT_PAGE_SIZE))) {
                    return -EIO;
                }
            } else {
                present = fgetc(stream);
                if (present == EOF ||
                    (present == 1 && fread(page, CHECKPOINT_PAGE_SIZE, 1, stream) != 1)) {
                    return -EIO;
                }
                if (present > 1) {
                    return -EINVAL;
                }
            }
            if (present) {
                sum ^= page_xor(page);
            }
        }
    }
    return checkpoint_words(stream, &sum, 1, save);
}

static FILE* open_checkpoint(int dir, bool save) {
    int flags = save ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY;
    int fd = openat(dir, checkpoint_file, flags | O_CLOEXEC, 0644);
    if (fd < 0) {
        return NULL;
    }
    FILE* stream = fdopen(fd, save ? "wb" : "rb");
    if (!stream) {
        int error = errno;
        close(fd);
        errno = error;
    }
    return stream;
}

static FILE* open_saved_checkpoint(const char* directory) {
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        return NULL;
    }
    FILE* stream = open_checkpoint(dir, false);
    int error = errno;
    close(dir);
    errno = error;
    return stream;
}

static int read_checkpoint_header(const char* directory, CheckpointHeader* header) {
    FILE* stream = open_saved_checkpoint(directory);
    if (!stream) {
        return -errno;
    }
    return close_stream(stream, checkpoint_header(stream, header, false));
}

static int publish_checkpoint(const char* directory, const char* temporary, int staged) {
    if (rename(temporary, directory) == 0) {
        return 0;
    }
    if (errno != ENOTEMPTY && errno != EEXIST) {
        return -errno;
    }
    int current = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (current < 0) {
        return -errno;
    }
    /* Replacing a single file keeps readers on one complete snapshot. */
    int status = renameat(staged, checkpoint_file, current, checkpoint_file) < 0 ? -errno : 0;
    close(current);
    return status;
}

typedef struct CheckpointDevice {
    const char* id;
    uint64_t resource[4]; /* Bus address space, base, size and IRQ. */
    void* opaque;
    int (*transfer)(void*, FILE*, bool);
    off_t start, end;
} CheckpointDevice;

static unsigned checkpoint_device_list(const MachineState* machine, CheckpointDevice* sections) {
    unsigned count = 0;
    for (unsigned i = 0; i < machine->io.device_count; i++) {
        const DeviceState* device = &machine->io.devices[i];
        if (device->ops->checkpoint_policy == IO_CHECKPOINT_SAVED) {
            const MemoryRegion* region = device->primary;
            sections[count++] = (CheckpointDevice){
                .id = device->ops->checkpoint_id,
                .resource = {region->kind, region->base, region->size,
                             region->irq},
                .opaque = device->opaque,
                .transfer = device->ops->checkpoint,
            };
        }
    }
    return count;
}

static int checkpoint_write_size(FILE* stream, off_t header) {
    off_t end = ftello(stream);
    if (end < 0 || fseeko(stream, header, SEEK_SET) < 0) {
        return -errno;
    }
    uint64_t bytes = end - header - sizeof(uint64_t);
    int status = checkpoint_u64(stream, true, &bytes);
    return status ? status : (fseeko(stream, end, SEEK_SET) < 0 ? -errno : 0);
}

static int checkpoint_save_device(FILE* stream, const CheckpointDevice* section) {
    bool save = true;
    char id[IO_CHECKPOINT_ID_SIZE];
    if (!section->id || strlen(section->id) >= sizeof(id)) {
        return -EINVAL;
    }
    strcpy(id, section->id);
    int status = checkpoint_string(stream, save, id, sizeof(id));
    if (!status) {
        status = checkpoint_words(stream, section->resource, ARRAY_SIZE(section->resource), save);
    }
    if (status) {
        return status;
    }
    off_t header = ftello(stream);
    if (header < 0) {
        return -errno;
    }
    uint64_t bytes = 0;
    CKPT_FIELD(bytes);
    status = section->transfer(section->opaque, stream, save);
    return status ? status : checkpoint_write_size(stream, header);
}

static int checkpoint_index_device(FILE* stream, CheckpointDevice* sections,
                                   unsigned count, off_t end) {
    bool save = false;
    char id[IO_CHECKPOINT_ID_SIZE];
    uint64_t resource[4], bytes = 0;
    int status = checkpoint_string(stream, save, id, sizeof(id));
    if (status) {
        return status;
    }
    CKPT_ARRAY(resource);
    CKPT_FIELD(bytes);
    off_t start = ftello(stream);
    if (start < 0) {
        return -errno;
    }
    if (start > end || bytes > (uint64_t)(end - start)) {
        return -EINVAL;
    }

    for (unsigned i = 0; i < count; i++) {
        CheckpointDevice* section = &sections[i];
        if (section->id && !strcmp(section->id, id) &&
            !memcmp(section->resource, resource, sizeof(resource))) {
            if (section->start) {
                return -EINVAL;
            }
            section->start = start;
            section->end = start + bytes;
            return fseeko(stream, section->end, SEEK_SET) < 0 ? -errno : 0;
        }
    }
    return -EINVAL;
}

/* The directory and small device records precede RAM. Index them now,
 * but install state only after RAM and the CPU registers are restored. */
typedef struct DeviceIndex {
    CheckpointDevice sections[ARRAY_SIZE(((IoBus*)0)->devices)];
    unsigned count;
} DeviceIndex;

static int checkpoint_devices(FILE* stream, const MachineState* machine, bool save,
                              DeviceIndex* index) {
    off_t header = ftello(stream);
    if (header < 0) {
        return -errno;
    }
    uint64_t bytes = 0;
    CKPT_FIELD(bytes);
    if (!save && machine->mode != MACHINE_MODE_SYSTEM) {
        /* Reference machines restore CPU and memory without instantiating devices. */
        uint8_t buffer[CHECKPOINT_PAGE_SIZE];
        while (bytes) {
            size_t chunk = MIN(bytes, sizeof(buffer));
            int status = checkpoint_bytes(stream, false, buffer, chunk);
            if (status) {
                return status;
            }
            bytes -= chunk;
        }
        return 0;
    }

    CheckpointDevice* sections = index->sections;
    unsigned count = index->count = checkpoint_device_list(machine, sections);
    unsigned entries = count;
    CKPT_FIELD(entries);
    if (entries != count) {
        return -EINVAL;
    }
    if (save) {
        for (unsigned i = 0; i < count; i++) {
            int status = checkpoint_save_device(stream, &sections[i]);
            if (status) {
                return status;
            }
        }
        return checkpoint_write_size(stream, header);
    }

    off_t start = ftello(stream);
    if (start < 0) {
        return -errno;
    }
    if (bytes < sizeof(uint64_t) || bytes - sizeof(uint64_t) > (uint64_t)(INT64_MAX - start)) {
        return -EINVAL;
    }
    off_t end = start + (bytes - sizeof(uint64_t));
    for (unsigned i = 0; i < count; i++) {
        int status = checkpoint_index_device(stream, sections, count, end);
        if (status) {
            return status;
        }
    }
    if (ftello(stream) != end) {
        return -EINVAL;
    }

    return 0;
}

static int restore_devices(FILE* stream, const DeviceIndex* index) {
    off_t end = ftello(stream);
    if (end < 0) {
        return -errno;
    }
    for (unsigned i = 0; i < index->count; i++) {
        const CheckpointDevice* section = &index->sections[i];
        if (fseeko(stream, section->start, SEEK_SET) < 0) {
            return -errno;
        }
        int status = section->transfer(section->opaque, stream, false);
        if (status) {
            return status;
        }
        if (ftello(stream) != section->end) {
            return -EINVAL;
        }
    }
    return fseeko(stream, end, SEEK_SET) < 0 ? -errno : 0;
}

static int checkpoint_runtime(FILE* stream, CPUState* cpu, MachineState* machine, bool save) {
    bool halted = cpu->runtime.halted != 0;
    uint64_t elapsed_ns = save ? machine_clock_ns(machine) : 0;
    CKPT_FIELD(halted);
    CKPT_FIELD(cpu->runtime.icount);
    CKPT_FIELD(elapsed_ns);
    CKPT_FIELD(machine->rtc_epoch_ns);
    if (!save && machine->mode != MACHINE_MODE_DIFF) {
        /* Count only instructions retired after this point at the new rate.
         * A changed shift must never rescale an already elapsed interval. */
        machine->virtual_clock = (VirtualClock){
            .elapsed_ns = elapsed_ns,
            .base_icount = cpu->runtime.icount,
        };
        if (machine->mode == MACHINE_MODE_SYSTEM) {
            cpu->runtime.halted = halted;
        }
    }
    return 0;
}

static int checkpoint_payload(FILE* stream, CPUState* cpu, MachineState* machine,
                              bool save, bool check_cpu) {
    const char* model = cpu->model_name;
    CheckpointHeader header = {
        .model = model,
        .ram_size = machine->ram_size,
        .icount = machine->icount,
    };
    const char* board = machine->mc ? machine->mc->name : "flat";
    if (strlen(board) >= sizeof(header.machine)) {
        return -EINVAL;
    }
    strcpy(header.machine, board);
    DeviceIndex devices = {0};
    int status = checkpoint_header(stream, &header, save);
    if (!status && strcmp(model, header.model)) {
        return -EXDEV;
    }
    if (!status && (header.ram_size != machine->ram_size || strcmp(board, header.machine))) {
        return -EINVAL;
    }
    if (!status) {
        status = checkpoint_cpu_config(cpu, stream, save, check_cpu);
    }
    if (!status) {
        status = checkpoint_layout(stream, machine, save);
    }
    if (!status) {
        status = checkpoint_devices(stream, machine, save, &devices);
    }
    if (!status) {
        status = checkpoint_memory(stream, machine, save);
    }
    if (!status) {
        status = checkpoint_runtime(stream, cpu, machine, save);
    }
    if (!status) {
        status = checkpoint_cpu_state(cpu, stream, save);
        if (!save && interp_target.zero_reg) {
            interp_gprs(cpu)[0] = 0;
        }
    }
    if (!status && !save && devices.count) {
        status = restore_devices(stream, &devices);
    }
    return status;
}

bool checkpoint_prepare_restore(EmuOptions* opts) {
    CheckpointHeader header = {0};
    int status = read_checkpoint_header(opts->restore, &header);
    if (status) {
        const char* reason = strerror(-status);
        if (status == -EXDEV) {
            reason = "checkpoint CPU model is unavailable";
        } else if (status == -EPROTONOSUPPORT) {
            reason = "unsupported checkpoint format";
        } else if (status == -ENOTSUP) {
            reason = "checkpoint contains unsupported devices";
        }
        fprintf(stderr, "cannot read checkpoint %s: %s\n", opts->restore, reason);
        return false;
    }
    if (opts->ram_size_explicit && opts->ram_size != header.ram_size) {
        fprintf(stderr, "checkpoint RAM size (%" PRIu64 " bytes) does not match -m (%" PRIu64 " bytes)\n",
                header.ram_size, opts->ram_size);
        return false;
    }
    if (opts->icount.enabled) {
        if (header.icount.enabled && !opts->icount_sleep_set) {
            opts->icount.sleep = header.icount.sleep;
        }
    } else if (opts->icount_sleep_set) {
        if (!header.icount.enabled) {
            fputs("-icount sleep requires a shift or an instruction-clock checkpoint\n", stderr);
            return false;
        }
        opts->icount.enabled = true;
        opts->icount.shift = header.icount.shift;
    } else {
        opts->icount = header.icount;
    }
    opts->restore_model = header.model;
    opts->ram_size = header.ram_size;
    return true;
}

bool checkpoint_boot_restore(CPUState* cpu, const char* directory, bool check_cpu) {
    int status = restore_checkpoint(cpu, directory, check_cpu);
    if (status == -EXDEV) {
        fprintf(stderr, "checkpoint CPU does not match the requested model or extensions (%s)\n",
                cpu->model_name);
        return false;
    }
    if (status) {
        fprintf(stderr, "cannot restore checkpoint from %s: %s\n", directory, strerror(-status));
        return false;
    }
    return true;
}

static bool checkpoint_supported(const MachineState* machine) {
    for (unsigned i = 0; i < machine->io.device_count; i++) {
        if (machine->io.devices[i].ops->checkpoint_policy == IO_CHECKPOINT_BLOCKED) {
            return false;
        }
    }
    return true;
}

int save_checkpoint(CPUState* cpu, const char* prefix) {
    MachineState* machine = interp_cpu_machine(cpu);
    if (!checkpoint_supported(machine)) {
        return -ENOTSUP;
    }
    machine_update_timers(machine, interp_clock_read(cpu));
    char directory[PATH_MAX], temporary[PATH_MAX];
    int length = snprintf(directory, sizeof(directory), "%s_icount_%" PRIu64,
                          prefix, cpu->runtime.icount);
    if (length < 0 || (size_t)length >= sizeof(directory)) {
        return -ENAMETOOLONG;
    }
    length = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", directory);
    if (length < 0 || (size_t)length >= sizeof(temporary)) {
        return -ENAMETOOLONG;
    }
    if (!mkdtemp(temporary)) {
        return -errno;
    }

    int dir = open(temporary, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        int status = -errno;
        rmdir(temporary);
        return status;
    }
    FILE* stream = open_checkpoint(dir, true);
    int status = stream ? close_stream(stream, checkpoint_payload(stream, cpu, machine, true, false)) : -errno;
    if (!status) {
        status = publish_checkpoint(directory, temporary, dir);
    }
    if (status) {
        unlinkat(dir, checkpoint_file, 0);
    }
    close(dir);
    rmdir(temporary);
    return status;
}

int restore_checkpoint(CPUState* cpu, const char* directory, bool check_cpu) {
    MachineState* machine = interp_cpu_machine(cpu);
    if (!checkpoint_supported(machine)) {
        return -ENOTSUP;
    }
    FILE* stream = open_saved_checkpoint(directory);
    if (!stream) {
        return -errno;
    }

    interp_tlb_flush(cpu);
    int status = checkpoint_payload(stream, cpu, machine, false, check_cpu);
    if (!status) {
        if (fgetc(stream) != EOF) {
            status = -EINVAL;
        } else if (ferror(stream)) {
            status = -EIO;
        }
    }
    status = close_stream(stream, status);
    if (!status) {
        /* Publish restored IRQ levels only after validating the full stream. */
        machine_devices_loaded(machine);
    }
    return status;
}
#endif
