/* Each loaded module owns its image, linked globals and resolved entry points. */
#include "qemu/osdep.h"
#include "internal.h"
#include "hw/accel/b200/capture.h"
#include "qemu/bswap.h"
#include <fenv.h>

struct CUfunc_st {
    CUfunction next;
    CUmodule module;
    B200Kernel kernel;
    unsigned max_dynamic;
};

struct CUmod_st {
    CUmodule next;
    CUfunction functions;
    Allocation *code, *storage;
    B200Image image;
};

static char diagnostic[512];

const char* aemu_cuda_diagnostic(void) {
    return diagnostic;
}

uint64_t aemu_cuda_launches(void) {
    return cuda_current ? cuda_current->engine.context.cubin_launches : 0;
}

int aemu_cuda_capture_saved(void) {
    return cuda_current && cuda_current->grid_saved;
}

CUresult cuda_load_elf(CUmodule* out, const CudaImage* image) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (image->size > B200_MAX_IMAGE) {
        return CUDA_ERROR_INVALID_IMAGE;
    }
    CUmodule mod = calloc(1, sizeof(*mod));
    if (!mod) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    CUresult rc = CUDA_ERROR_OUT_OF_MEMORY;
    mod->code = cuda_allocate(image->size, CUDA_INTERNAL);
    if (!mod->code) {
        goto fail;
    }
    mod->code->readonly = true;
    rc = cuda_copy_image(mod->code->data, image);
    if (rc) {
        goto fail;
    }
    if (!b200_image_open(&mod->image, mod->code->data, image->size)) {
        rc = CUDA_ERROR_INVALID_IMAGE;
        goto fail;
    }
    if (mod->image.storage_bytes) {
        mod->storage = cuda_allocate(mod->image.storage_bytes, CUDA_INTERNAL);
        if (!mod->storage) {
            rc = CUDA_ERROR_OUT_OF_MEMORY;
            goto fail;
        }
    }
    B200Link link = {
        .image = mod->code->base,
        .code = mod->code->data,
        .storage = mod->storage ? mod->storage->base : 0,
        .data = mod->storage ? mod->storage->data : NULL,
    };
    if (!b200_image_link(&mod->image, &link)) {
        rc = CUDA_ERROR_NOT_SUPPORTED;
        goto fail;
    }
    mod->next = cuda_current->modules;
    cuda_current->modules = mod;
    *out = mod;
    return CUDA_SUCCESS;

fail:
    cuda_release(mod->storage);
    cuda_release(mod->code);
    free(mod);
    return rc;
}

static bool valid_module(CUmodule mod) {
    return cuda_current && CUDA_LIST_FIND(cuda_current->modules, mod);
}

static bool valid_function(CUfunction func) {
    for (CUmodule m = cuda_current ? cuda_current->modules : NULL; m; m = m->next) {
        for (CUfunction f = m->functions; f; f = f->next) {
            if (f == func) {
                return true;
            }
        }
    }
    return false;
}

CUresult cuModuleUnload(CUmodule mod) {
    if (!valid_module(mod)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    CUDA_LIST_REMOVE(cuda_current->modules, mod);
    while (mod->functions) {
        CUfunction f = mod->functions;
        mod->functions = f->next;
        cuda_graph_unload(f);
        free(f->kernel.params);
        free(f);
    }
    cuda_release(mod->storage);
    cuda_release(mod->code);
    free(mod);
    return CUDA_SUCCESS;
}

CUresult cuModuleGetFunction(CUfunction* out, CUmodule mod, const char* name) {
    if (!valid_module(mod)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (!out || !name || !*name) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    for (CUfunction f = mod->functions; f; f = f->next) {
        if (!strcmp(f->kernel.name, name)) {
            *out = f;
            return CUDA_SUCCESS;
        }
    }
    for (unsigned i = 1; i < mod->image.count; i++) {
        const char* entry = b200_entry_name(&mod->image, i);
        if (entry && !strcmp(entry, name)) {
            CUfunction f = calloc(1, sizeof(*f));
            if (!f) {
                return CUDA_ERROR_OUT_OF_MEMORY;
            }
            if (!b200_kernel_open(&mod->image, entry, &f->kernel)) {
                free(f);
                return CUDA_ERROR_INVALID_IMAGE;
            }
            f->module = mod;
            f->max_dynamic = AEMU_B200_MAX_SHARED - f->kernel.shared;
            f->next = mod->functions;
            mod->functions = f;
            *out = f;
            return CUDA_SUCCESS;
        }
    }
    return CUDA_ERROR_NOT_FOUND;
}

CUresult cuda_child_function(CUfunction parent, uint64_t entry, CUfunction* child) {
    CUmodule mod = parent->module;
    const char* name = b200_entry_at(&mod->image, entry - mod->code->base);
    return name ? cuModuleGetFunction(child, mod, name) : CUDA_ERROR_INVALID_HANDLE;
}

CUresult cuModuleGetGlobal(CUdeviceptr* addr, size_t* size, CUmodule mod, const char* name) {
    if (!valid_module(mod)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (!name || (!addr && !size)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    uint64_t offset;
    size_t len;
    if (!mod->storage || !b200_global(&mod->image, name, &offset, &len)) {
        return CUDA_ERROR_NOT_FOUND;
    }
    if (addr) {
        *addr = mod->storage->base + offset;
    }
    if (size) {
        *size = len;
    }
    return CUDA_SUCCESS;
}

CUresult cuOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(
    int* blocks, CUfunction func, int threads, size_t shared, unsigned flags) {
    if (!valid_function(func)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    /* The functional model has no shared-memory/cache carveout. */
    if (!blocks || threads <= 0 || flags > 1) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *blocks = threads > MAX_WARPS * LANES || shared > func->max_dynamic ? 0 : b200_blocks_per_sm(threads, func->kernel.shared + shared);
    return CUDA_SUCCESS;
}

CUresult cuOccupancyMaxActiveBlocksPerMultiprocessor(int* blocks, CUfunction func,
                                                     int threads, size_t shared) {
    return cuOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(blocks, func, threads, shared, 0);
}

CUresult cuFuncSetAttribute(CUfunction func, int attr, int value) {
    if (!valid_function(func)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (attr == CU_FUNC_ATTRIBUTE_NON_PORTABLE_CLUSTER_SIZE_ALLOWED) {
        /* Opting in does not raise the engine's eight-block limit. */
        return value == 0 || value == 1 ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
    }
    if (attr != CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_SIZE_BYTES) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    if (value < 0 || (unsigned)value > AEMU_B200_MAX_SHARED - func->kernel.shared) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    func->max_dynamic = value;
    return CUDA_SUCCESS;
}

CUresult cuFuncGetParamInfo(CUfunction func, size_t index, size_t* offset, size_t* size) {
    if (!valid_function(func)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    B200Kernel* k = &func->kernel;
    if (!offset || !size || index >= k->count) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *offset = k->params[index].offset;
    *size = k->params[index].size;
    return CUDA_SUCCESS;
}

CUresult aemu_cuda_entry(CUmodule mod, unsigned* index, const char** name) {
    if (!valid_module(mod)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (!index || !name) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    while (*index < mod->image.count) {
        *name = b200_entry_name(&mod->image, (*index)++);
        if (*name) {
            return CUDA_SUCCESS;
        }
    }
    return CUDA_ERROR_NOT_FOUND;
}

CUresult aemu_cuda_inspect(CUfunction f, size_t* bytes, size_t* instructions,
                           size_t* decoded, unsigned* shared) {
    if (!valid_function(f)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    B200Kernel* k = &f->kernel;
    if (bytes) {
        *bytes = k->param_bytes;
    }
    if (shared) {
        *shared = k->shared;
    }
    if (instructions) {
        *instructions = k->text.size / 16;
    }
    if (decoded) {
        const uint8_t* text = f->module->image.data + k->text.offset;
        *decoded = 0;
        for (unsigned i = 0; i < k->text.size; i += 16) {
            *decoded += b200_decodes(text + i);
        }
    }
    return CUDA_SUCCESS;
}

static bool pack(const B200Kernel* k, uint8_t* packed, void** args, void** extra) {
    if (extra) {
        const void* buf = NULL;
        const size_t* size = NULL;
        if (args) {
            return false;
        }
        for (unsigned i = 0; extra[i]; i += 2) {
            if (extra[i] == CU_LAUNCH_PARAM_BUFFER_POINTER && !buf) {
                buf = extra[i + 1];
            } else if (extra[i] == CU_LAUNCH_PARAM_BUFFER_SIZE && !size) {
                size = extra[i + 1];
            } else {
                return false;
            }
        }
        if (!buf || !size || *size != k->param_bytes) {
            return false;
        }
        memcpy(packed, buf, *size);
    } else {
        for (unsigned i = 0; i < k->count; i++) {
            if (!args || !args[i]) {
                return false;
            }
            memcpy(packed + k->params[i].offset, args[i], k->params[i].size);
        }
    }
    return true;
}

CUresult cuda_prepare_kernel(CUfunction f, GridShape shape, unsigned shared, CudaNode** out) {
    if (!valid_function(f)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    B200Kernel* k = &f->kernel;
    unsigned allocated;
    if (shared > f->max_dynamic || !b200_cubin_clusters(k, &shape) ||
        !b200_kernel_layout(k, &shape, shared, &allocated)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    unsigned error = b200_geometry(&shape, allocated);
    if (error) {
        return error == AEMU_ACCEL_UNSUPPORTED ? CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE : CUDA_ERROR_INVALID_VALUE;
    }
    CudaNode* node = calloc(1, sizeof(*node) + k->param_bytes);
    if (!node) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    *node = (CudaNode){
        .op = CUDA_KERNEL,
        .function = f,
        .shape = shape,
        .shared = shared,
        .param_bytes = k->param_bytes,
    };
    *out = node;
    return CUDA_SUCCESS;
}

CUresult cuLaunchKernelEx(const CUlaunchConfig* config, CUfunction f, void** args, void** extra) {
    if (!config || (config->numAttrs && !config->attrs)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    GridShape shape = {
        .dim = {config->gridDimX, config->gridDimY, config->gridDimZ},
        .block = {config->blockDimX, config->blockDimY, config->blockDimZ},
    };
    CUstream stream = config->hStream;
    unsigned shared = config->sharedMemBytes;
    for (unsigned i = 0; i < config->numAttrs; i++) {
        const CUlaunchAttribute* attr = &config->attrs[i];
        switch (attr->id) {
        case CU_LAUNCH_ATTRIBUTE_IGNORE:
        case CU_LAUNCH_ATTRIBUTE_PROGRAMMATIC_STREAM_SERIALIZATION:
            /* PDL permits overlap. Eager streams always retire the
             * predecessor before issuing a dependent grid. */
            break;
        case CU_LAUNCH_ATTRIBUTE_CLUSTER_DIMENSION:
            shape.explicit_cluster = true;
            shape.cluster[0] = attr->value.clusterDim.x;
            shape.cluster[1] = attr->value.clusterDim.y;
            shape.cluster[2] = attr->value.clusterDim.z;
            break;
        case CU_LAUNCH_ATTRIBUTE_COOPERATIVE:
            shape.cooperative = attr->value.cooperative;
            break;
        default:
            return CUDA_ERROR_NOT_SUPPORTED;
        }
    }
    diagnostic[0] = 0;
    CUresult rc = cuda_check_stream(stream);
    if (rc) {
        return rc;
    }
    CudaNode* node;
    rc = cuda_prepare_kernel(f, shape, shared, &node);
    if (rc) {
        return rc;
    }
    if (!pack(&f->kernel, node->params, args, extra)) {
        free(node);
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (stream && stream->capture.graph) {
        return cuda_capture(stream, node);
    }
    rc = cuda_dispatch(node, false);
    free(node);
    return rc;
}

CUresult cuda_execute(const CudaNode* node) {
    cuda_current->grid_saved = false;
    CUfunction f = node->function;
    if (!f) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    diagnostic[0] = 0;
    CUresult rc = CUDA_SUCCESS;
    B200Kernel* k = &f->kernel;
    CUmodule mod = f->module;
    B200* s = &cuda_current->engine;
    AccelCommand* cmd = &s->parent.cmd;
    Allocation* barrier = NULL;
    if (node->shape.cooperative) {
        barrier = cuda_allocate(16, CUDA_INTERNAL);
        if (!barrier) {
            return CUDA_ERROR_OUT_OF_MEMORY;
        }
    }
    fenv_t saved;
    fegetenv(&saved);
    fesetenv(FE_DFL_ENV);
    if (!b200_launch_kernel(s, k, mod->code->base, mod->storage ? mod->storage->base : 0,
                            &node->shape, node->shared,
                            CUDA_CB0_BASE + k->param_base, node->params, k->param_bytes)) {
        rc = CUDA_ERROR_INVALID_VALUE;
    } else {
        if (barrier) {
            /* CUDA 12.8 this_grid() reads the high and low pointer
             * words from the primary cluster parameter table in CB0. */
            stl_le_p(s->constants + 0x254, barrier->base >> 32);
            stl_le_p(s->constants + 0x258, barrier->base);
        }
        b200_native_begin(s);
        while (b200_native_step(s, &cuda_current->grid_saved)) {
        }
#ifdef CONFIG_STAT
        const char* profile = getenv("AEMU_CUDA_PROFILE");
        if (profile && !strcmp(profile, "1")) {
            fprintf(stderr, "aemu-cuda profile kernel=%s steps=%" PRIu64, k->name, cmd->steps);
            b200_print_profile(stderr, &s->profile);
        }
#endif
        if (cmd->status != AEMU_ACCEL_DONE) {
            switch (cmd->error) {
            case AEMU_ACCEL_DMA_ERROR:
                rc = CUDA_ERROR_ILLEGAL_ADDRESS;
                break;
            case AEMU_ACCEL_LIMIT:
                rc = CUDA_ERROR_LAUNCH_TIMEOUT;
                break;
            case AEMU_ACCEL_BAD_INSN:
                rc = CUDA_ERROR_ILLEGAL_INSTRUCTION;
                break;
            case AEMU_ACCEL_UNSUPPORTED:
                rc = CUDA_ERROR_NOT_SUPPORTED;
                break;
            default:
                rc = CUDA_ERROR_LAUNCH_FAILED;
                break;
            }
        }
    }
    fesetenv(&saved);
    cuda_release(barrier);
    if (rc) {
        if (!cuda_current->pending_error) {
            cuda_current->pending_error = rc;
        }
        snprintf(diagnostic, sizeof(diagnostic),
                 "code=%u detail=%#x pc=%#" PRIx64 " warp=%u instruction=%016" PRIx64
                 "%016" PRIx64 " address=%#" PRIx64 " kernel=%.300s",
                 cmd->error, cmd->detail, s->pc ? s->pc - s->grid.entry : 0, s->warp_id,
                 s->hi, s->lo, cmd->fault, k->name);
    }
    return rc;
}

CUresult cuLaunchKernel(CUfunction f, unsigned gx, unsigned gy, unsigned gz,
                        unsigned bx, unsigned by, unsigned bz, unsigned shared,
                        CUstream stream, void** args, void** extra) {
    CUlaunchConfig cfg = {gx, gy, gz, bx, by, bz, shared, stream, NULL, 0};
    return cuLaunchKernelEx(&cfg, f, args, extra);
}

CUresult cuLaunchCooperativeKernel(CUfunction f, unsigned gx, unsigned gy, unsigned gz,
                                   unsigned bx, unsigned by, unsigned bz, unsigned shared,
                                   CUstream stream, void** args) {
    CUlaunchAttribute attr = {.id = CU_LAUNCH_ATTRIBUTE_COOPERATIVE, .value.cooperative = 1};
    CUlaunchConfig cfg = {gx, gy, gz, bx, by, bz, shared, stream, &attr, 1};
    return cuLaunchKernelEx(&cfg, f, args, NULL);
}
