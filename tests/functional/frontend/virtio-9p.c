/* Exercise 9P2000.L initialization, framing and read-only open flags. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-9p.h"

#include <assert.h>
#include <errno.h>
#include <string.h>

enum {
    P9_HDR_SIZE = 7,
    P9_RLERROR = 7,
    P9_TLOPEN = 12,
    P9_RLOPEN = 13,
    P9_TVERSION = 100,
    P9_RVERSION = 101,
    P9_TATTACH = 104,
    P9_RATTACH = 105,
    P9_TWALK = 110,
    P9_RWALK = 111,
    P9_DOTL_WRONLY = 1,
    P9_DOTL_CREATE = 00000100,
};

static uint8_t message[512], response[512];

static void put_string(uint8_t** p, const char* string) {
    unsigned size = strlen(string);
    stw_le_p(*p, size);
    *p += 2;
    memcpy(*p, string, size);
    *p += size;
}

static uint8_t* begin(unsigned type) {
    memset(message, 0, sizeof(message));
    message[4] = type;
    stw_le_p(message + 5, 0x1234);
    return message + P9_HDR_SIZE;
}

static VirtioResult send_message(VirtioDevice* dev, uint8_t* end, uint32_t* used) {
    stl_le_p(message, end - message);
    memset(response, 0, sizeof(response));
    struct iovec out = {message, end - message};
    struct iovec in = {response, sizeof(response)};
    VirtioRequest req = {.out = &out, .out_num = 1, .in = &in, .in_num = 1};
    return dev->ops->request(dev->opaque, &req, used);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    VirtioDevice dev;
    uint32_t used;
    assert(virtio_9p_init(&dev, argv[1], "tag", false));

    /* Tversion must work immediately after initialization, before any
     * transport reset has initialized the session size. */
    uint8_t* p = begin(P9_TVERSION);
    stl_le_p(p, 8192);
    p += 4;
    put_string(&p, "9P2000.L");
    assert(send_message(&dev, p, &used) == VIRTIO_COMPLETE);
    assert(ldl_le_p(response) == used && response[4] == P9_RVERSION);
    assert(lduw_le_p(response + 5) == 0x1234);
    assert(ldl_le_p(response + P9_HDR_SIZE) == 8192);
    assert(lduw_le_p(response + P9_HDR_SIZE + 4) == 8);
    assert(!memcmp(response + P9_HDR_SIZE + 6, "9P2000.L", 8));

    p = begin(P9_TATTACH);
    stl_le_p(p, 1);
    p += 4;
    stl_le_p(p, UINT32_MAX); /* afid: no fid */
    p += 4;
    put_string(&p, "root");
    put_string(&p, "");
    stl_le_p(p, 0);
    p += 4;
    assert(send_message(&dev, p, &used) == VIRTIO_COMPLETE);
    assert(response[4] == P9_RATTACH);

    p = begin(P9_TWALK);
    stl_le_p(p, 1);
    p += 4;
    stl_le_p(p, 2);
    p += 4;
    stw_le_p(p, 1);
    p += 2;
    put_string(&p, "file");
    assert(send_message(&dev, p, &used) == VIRTIO_COMPLETE);
    assert(response[4] == P9_RWALK);

    /* Linux passes O_CREAT through Tlopen for an existing file. Read-only
     * opens must ignore it; write access must still fail with EROFS. */
    p = begin(P9_TLOPEN);
    stl_le_p(p, 2);
    p += 4;
    stl_le_p(p, P9_DOTL_CREATE);
    p += 4;
    assert(send_message(&dev, p, &used) == VIRTIO_COMPLETE);
    assert(response[4] == P9_RLOPEN);

    p = begin(P9_TWALK);
    stl_le_p(p, 1);
    p += 4;
    stl_le_p(p, 3);
    p += 4;
    stw_le_p(p, 1);
    p += 2;
    put_string(&p, "file");
    assert(send_message(&dev, p, &used) == VIRTIO_COMPLETE);
    assert(response[4] == P9_RWALK);

    p = begin(P9_TLOPEN);
    stl_le_p(p, 3);
    p += 4;
    stl_le_p(p, P9_DOTL_CREATE | P9_DOTL_WRONLY);
    p += 4;
    assert(send_message(&dev, p, &used) == VIRTIO_COMPLETE);
    assert(response[4] == P9_RLERROR);
    assert(ldl_le_p(response + P9_HDR_SIZE) == EROFS);

    dev.ops->destroy(dev.opaque);
    return 0;
}
