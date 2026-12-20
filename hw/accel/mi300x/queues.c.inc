/* Privileged PM4 queue management. The kernel queue (KIQ) selects
 * hardware slots directly. The HSA interface queue (HIQ) builds a
 * resident set from a RUN_LIST and the SET_RESOURCES masks. */
static bool map_process(MIQueue *hiq, const uint32_t *d)
{
    MIPCI *s = hiq->gpu;
    unsigned pasid = d[1] & 0xffff;
    unsigned id = 0;
    for (unsigned i = 1; i < VMIDS; i++) {
        if (!(hiq->vmid_mask & (1u << i))) {
            continue;
        }
        if (s->ih.pasid[i] == pasid) {
            id = i;
            break;
        }
        if (!id && !s->ih.pasid[i]) {
            id = i;
        }
    }
    if (!pasid || !id) {
        return reject(hiq, d[0]);
    }
    uint64_t base = mi_pair(d[2], d[3]);
    s->gfxhub.vm[id].base = s->mmhub.vm[id].base = base;
    s->ih.pasid[id] = s->ih.pasid[id + VMIDS] = pasid;
    hiq->process = id;
    return end_packet(hiq);
}

static MIQueue *free_queue(MIQueue *hiq, bool sdma)
{
    MIPCI *s = hiq->gpu;
    if (sdma) {
        for (unsigned i = CP_QUEUES + 1; i < QUEUES; i++) {
            if (i != CP_QUEUES + 3 && !s->q[i].active) {
                return &s->q[i];
            }
        }
    } else {
        for (uint64_t mask = hiq->resources; mask; mask &= mask - 1) {
            MIQueue *q = &s->q[ctz64(mask)];
            if (!q->active) {
                return q;
            }
        }
    }
    return NULL;
}

/* The v9_mqd hardware context starts at dword 128. v9_sdma_mqd
 * instead starts with the RLC register image at dword 0. */
static bool map_queue(MIQueue *manager, const uint32_t *d)
{
    MIQueue *q;
    unsigned engine = extract32(d[1], 26, 3);
    unsigned ext = extract32(d[1], 2, 2);
    unsigned selection = extract32(d[1], 4, 2);
    uint64_t address = mi_pair(d[3], d[4]);
    if ((d[1] >> 29) != 1 || (address & 255) || address > UINT64_MAX - 768) {
        return reject(manager, d[0]);
    }
    if (manager->is_hiq) {
        bool sdma = (!ext && engine == 2) || (ext == 1 && !engine);
        if (!manager->process || selection != 1 || (!sdma && (ext || engine))) {
            return reject(manager, d[0]);
        }
        q = free_queue(manager, sdma);
    } else {
        unsigned index = extract32(d[1], 13, 6);
        if (selection || engine > 1 || extract32(d[1], 18, 2) > 1 ||
            (!engine && !(manager->resources & (UINT64_C(1) << index)))) {
            return reject(manager, d[0]);
        }
        q = &manager->gpu->q[index];
    }
    if (!q || q == manager || q->cmd.status == AEMU_ACCEL_BUSY) {
        return reject(manager, d[0]);
    }
    uint64_t mqd_addr = address + (is_sdma(q) ? 0 : 512);
    uint8_t *mqd = map(manager, mqd_addr, 256, MI_READ);
    if (!mqd) {
        return false;
    }
    queue_reset(q);
    q->mqd = mqd_addr;
    q->is_hiq = !manager->is_hiq && engine == 1;
    q->managed = manager->is_hiq;
    q->vmid = q->managed ? manager->process : extract32(d[1], 8, 4);
    q->db_offset = d[2] & 0x0ffffffc;
    q->poll = mi_pair(d[5], d[6]);
    if (is_sdma(q)) {
        q->control = ldl_le_p(mqd) | AEMU_MI_SDMA_RB_ENABLE;
        q->base = ldq_le_p(mqd + 4);
        q->head = ldq_le_p(mqd + 12);
        q->report = mi_pair(ldl_le_p(mqd + 36), ldl_le_p(mqd + 32));
        q->doorbell = AEMU_MI_SDMA_DOORBELL_ENABLE;
    } else {
        q->base = ldq_le_p(mqd + 8 * 4);
        q->head = (uint64_t)ldl_le_p(mqd + 10 * 4) << 2;
        q->report = ldq_le_p(mqd + 11 * 4);
        q->control = ldl_le_p(mqd + 17 * 4);
        q->aql = ldl_le_p(mqd + 53 * 4) & 1;
        if (q->aql) {
            q->head = ldq_le_p(mqd + 57 * 4) << 6;
            /* amd_queue_t write_dispatch_id/read_dispatch_id offsets. */
            if (q->report >= 128 && q->report - 72 == q->poll) {
                q->queue_ptr = q->report - 128;
            }
        }
        q->doorbell = AEMU_MI_CP_DOORBELL_ENABLE | q->db_offset;
    }
    q->tail = q->head;
    q->wptr = is_sdma(q) ? q->head : q->head >> 2;
    q->poll_pending = q->poll != 0;
    queue_activate(q);
    return end_packet(manager);
}

static bool unmap_queues(MIQueue *manager, const uint32_t *d)
{
    MIPCI *s = manager->gpu;
    unsigned selection = extract32(d[1], 4, 2);
    unsigned action = d[1] & 3;
    if (!selection && (d[1] >> 29) != 1) {
        return reject(manager, d[0]);
    }
    for (unsigned i = 0; i < QUEUES; ++i) {
        MIQueue *q = &s->q[i];
        if (!q->active || q == manager || q->managed != manager->is_hiq ||
            (!selection && q->db_offset != (d[2] & 0x0ffffffc)) ||
            (selection == 1 && s->ih.pasid[q->vmid] != (d[2] & 0xffff)) ||
            (selection > 1 && !q->managed)) {
            continue;
        }
        if (action == 3) { /* preempt without unmapping, signal completion */
            if (q->cmd.status == AEMU_ACCEL_BUSY) {
                return true;
            }
            if (!write_memory(manager, mi_pair(d[3], d[4]), d[5], 4)) {
                return false;
            }
            break;
        }
        if (q->managed && action != 1) {
            uint8_t *mqd = map(manager, q->mqd, 256, MI_WRITE);
            if (!mqd) {
                return false;
            }
            if (is_sdma(q)) {
                stq_le_p(mqd + 12, q->head);
                stq_le_p(mqd + 20, q->wptr);
            } else {
                stl_le_p(mqd + 10 * 4, q->head >> 2);
                stq_le_p(mqd + 54 * 4, q->wptr);
                stq_le_p(mqd + 57 * 4, q->head >> 6);
            }
        }
        queue_reset(q);
    }
    if (manager->is_hiq && selection) {
        manager->process = 0;
        for (unsigned id = 1; id < VMIDS; ++id) {
            if ((manager->vmid_mask & (1u << id)) &&
                (selection != 1 || s->ih.pasid[id] == (d[2] & 0xffff))) {
                s->ih.pasid[id] = s->ih.pasid[VMIDS + id] = 0;
                s->gfxhub.vm[id].base = s->mmhub.vm[id].base = 0;
            }
        }
    }
    irq_update(s);
    return end_packet(manager);
}

static bool manage_queues(MIQueue *q, const uint32_t *d, unsigned n)
{
    if (vmid(q) || !(q->control & (1u << 30))) {
        return reject(q, d[0]);
    }
    switch ((d[0] >> 8) & 255) {
    case 0xa0: /* SET_RESOURCES */
        if (n != 8) {
            return reject(q, d[0]);
        }
        q->vmid_mask = d[1];
        q->resources = mi_pair(d[2], d[3]);
        break;
    case 0xa1: /* MAP_PROCESS */
        return n == 21 && q->is_hiq ? map_process(q, d) : reject(q, d[0]);
    case 0xa2: /* MAP_QUEUES */
        return n == 7 ? map_queue(q, d) : reject(q, d[0]);
    case 0xa3: /* UNMAP_QUEUES */
        return n == 6 ? unmap_queues(q, d) : reject(q, d[0]);
    case 0xa4: /* QUERY_STATUS */
        if (n != 7 || (d[1] >> 30) != 2) {
            return reject(q, d[0]);
        }
        if (!write_memory(q, mi_pair(d[3], d[4]), mi_pair(d[5], d[6]), 8)) {
            return false;
        }
        break;
    case 0xa5: /* RUN_LIST, resident queues only */
        if (n != 4 || !q->is_hiq || !(d[3] & (1u << 23))) {
            return reject(q, d[0]);
        }
        q->process = 0;
        return indirect(q, mi_pair(d[1], d[2]), d[3] & 0xfffff, 0);
    default:
        return reject(q, d[0]);
    }
    return end_packet(q);
}
