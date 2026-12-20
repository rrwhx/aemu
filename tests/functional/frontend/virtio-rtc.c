/* Check VirtIO RTC request validation and basic request framing. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-rtc.h"

#include <assert.h>
#include <linux/virtio_rtc.h>
#include <string.h>

enum { READ_TIME = UINT64_C(0x123456789) };

uint64_t machine_rtc_read_ns(const MachineState* machine) {
    (void)machine;
    return READ_TIME;
}

int main(void) {
    MachineState machine = {0};
    VirtioDevice dev;
    assert(virtio_rtc_init(&dev, &machine));

    uint8_t request[32], response[32];
    struct iovec out = {request, sizeof(request)};
    struct iovec in = {response, sizeof(response)};
    VirtioRequest req = {.out = &out, .out_num = 1, .in = &in, .in_num = 1};
    uint32_t used;

    memset(request, 0, sizeof(request));
    req.out_num = 0;
    assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_INVALID);
    req.out_num = 1;
    req.in_num = 0;
    assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_INVALID);
    req.in_num = 1;
    out.iov_len = sizeof(struct virtio_rtc_req_head) - 1;
    assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_INVALID);

    out.iov_len = sizeof(struct virtio_rtc_req_cfg);
    stw_le_p(request, VIRTIO_RTC_REQ_CFG);
    memset(response, 0xff, sizeof(response));
    assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_COMPLETE);
    assert(used == sizeof(struct virtio_rtc_resp_cfg));
    assert(!response[0] && lduw_le_p(response + 8) == 1);

    /* A short per-clock request is a request error reply, unlike a short
     * common header which invalidates the virtqueue. */
    stw_le_p(request, VIRTIO_RTC_REQ_READ);
    out.iov_len = sizeof(struct virtio_rtc_req_head);
    memset(response, 0xff, sizeof(response));
    assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_COMPLETE);
    assert(used == sizeof(struct virtio_rtc_resp_head));
    assert(response[0] == VIRTIO_RTC_S_EINVAL);

    memset(request, 0, sizeof(request));
    out.iov_len = sizeof(struct virtio_rtc_req_read);
    stw_le_p(request, VIRTIO_RTC_REQ_READ);
    memset(response, 0xff, sizeof(response));
    assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_COMPLETE);
    assert(used == sizeof(struct virtio_rtc_resp_read));
    assert(!response[0] && ldq_le_p(response + 8) == READ_TIME);
    return 0;
}
