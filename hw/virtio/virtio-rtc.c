#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-rtc.h"

#include <linux/virtio_ids.h>
#include <linux/virtio_rtc.h>

static VirtioResult rtc_request(void* opaque, VirtioRequest* req, uint32_t* used) {
    const MachineState* machine = opaque;
    union virtio_rtc_req_requestq request = {0};
    union virtio_rtc_resp_requestq response = {0};
    struct virtio_rtc_resp_head* head = &response.cfg.head;
    size_t reply_size = sizeof(*head);

    if (!req->out_num || !req->in_num) {
        return VIRTIO_INVALID;
    }
    size_t len = virtio_iov_read(req->out, req->out_num, 0, &request, sizeof(request));
    uint64_t capacity = virtio_iov_size(req->in, req->in_num);
    if (len < sizeof(request.cfg.head)) {
        return VIRTIO_INVALID;
    }
    uint16_t type = le16_to_cpu(request.cfg.head.msg_type);

    if (type == VIRTIO_RTC_REQ_CFG) {
        response.cfg.num_clocks = cpu_to_le16(1);
        reply_size = sizeof(response.cfg);
    } else if (type != VIRTIO_RTC_REQ_READ && type != VIRTIO_RTC_REQ_CLOCK_CAP &&
               type != VIRTIO_RTC_REQ_CROSS_CAP) {
        head->status = VIRTIO_RTC_S_EOPNOTSUPP;
    } else if (len < sizeof(request.read)) {
        /* All three per-clock requests are 16 bytes with clock_id at offset 8. */
        head->status = VIRTIO_RTC_S_EINVAL;
    } else if (request.read.clock_id != 0) {
        head->status = VIRTIO_RTC_S_ENODEV;
    } else {
        switch (type) {
        case VIRTIO_RTC_REQ_READ:
            response.read.clock_reading = cpu_to_le64(machine_rtc_read_ns(machine));
            reply_size = sizeof(response.read);
            break;
        case VIRTIO_RTC_REQ_CLOCK_CAP:
            response.clock_cap.type = VIRTIO_RTC_CLOCK_UTC_SMEARED;
            response.clock_cap.leap_second_smearing = VIRTIO_RTC_SMEAR_UNSPECIFIED;
            reply_size = sizeof(response.clock_cap);
            break;
        case VIRTIO_RTC_REQ_CROSS_CAP:
            /* Recognized hardware counters have zero cross-timestamp capabilities. */
            if (request.cross_cap.hw_counter == VIRTIO_RTC_COUNTER_ARM_VCT ||
                request.cross_cap.hw_counter == VIRTIO_RTC_COUNTER_X86_TSC) {
                reply_size = sizeof(response.cross_cap);
            } else {
                head->status = VIRTIO_RTC_S_EOPNOTSUPP;
            }
            break;
        }
    }
    if (capacity < reply_size) {
        head->status = VIRTIO_RTC_S_EINVAL;
        reply_size = sizeof(*head);
    }
    *used = virtio_iov_write(req->in, req->in_num, 0, &response, reply_size);
    return VIRTIO_COMPLETE;
}

bool virtio_rtc_init(VirtioDevice* dev, MachineState* machine) {
    static const VirtioDeviceOps ops = {
        .kind = DEVICE_VIRTIO_RTC,
        .id = VIRTIO_ID_CLOCK,
        .queues = 1,
        .queue_size = 64,
        .request = rtc_request,
    };
    *dev = (VirtioDevice){.ops = &ops, .opaque = machine};
    return true;
}
