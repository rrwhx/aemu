#ifndef AEMU_GB100_RM_H
#define AEMU_GB100_RM_H

#include "gsp.h"

/* Capacities in the guest's control structures. They set the wire
 * sizes and offsets independently of the GPU's simulated topology. */
typedef struct RmLayout {
    unsigned tpcs, sms, sm_stride, fifo_entry, skyline, gpu_info;
    unsigned channel_engine, ctx_share, ce_mapping, ce_config;
    unsigned intr_size, intr_categories, trace_buffers;
} RmLayout;

GspObject* rm_lookup(Gsp* g, uint32_t client, uint32_t handle);
GspObject* rm_new_object(Gsp* g, uint32_t client, uint32_t parent, uint32_t handle, uint32_t type);
void rm_bind_va(GspObject* o, GspAddressSpace* va);
uint32_t rm_alloc_memory(PCIDevice* dev, Gsp* g, const uint8_t* p, unsigned len);
uint32_t rm_allocate(PCIDevice* dev, Gsp* g, uint8_t* p, unsigned len,
                     const RmLayout* layout);
uint32_t rm_duplicate(Gsp* g, uint8_t* p, unsigned len);
uint32_t rm_release(Gsp* g, uint8_t* p, unsigned len);
bool rm_alloc_event(Gsp* g, GspObject* o, const uint8_t* params, unsigned len);
void rm_free_resources(Gsp* g, GspObject* o);
bool rm_event_control(PCIDevice* dev, Gsp* g, uint32_t client, uint32_t handle, uint32_t command,
                      const uint8_t* params, unsigned len);

#endif
