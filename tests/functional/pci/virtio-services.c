/* Device-level checks with no external kernel, guest tools or libslirp. */
#include "qemu/osdep.h"
#include "hw/virtio/virtio-stream.h"
#include "qemu/bswap.h"

#include <linux/virtio_config.h>
#include <linux/virtio_vsock.h>
#include <sys/socket.h>

static unsigned changes;

static void notify(VirtioDevice* dev, unsigned queue, unsigned events) {
    assert(events == VIRTIO_NOTIFY_CONFIG);
    ++changes;
}

static void start(VirtioDevice* v, VirtioQueue* queues, const DMAAddressSpace* dma) {
    virtio_init(v, queues, dma, notify);
    virtio_set_features(v, 1, 1);
    virtio_set_status(v, VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    assert(virtio_driver_ready(v));
}

static void test_stream(bool vsock) {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    VirtioDevice v;
    VirtioQueue queues[3] = {0};
    DMAAddressSpace dma = {.enabled = true};
    DeviceKind kind = vsock ? DEVICE_VIRTIO_VSOCK : DEVICE_VIRTIO_CONSOLE;
    assert(virtio_stream_init(&v, kind, pair[0], NULL, vsock ? 9 : 0, vsock ? 1234 : 0));
    close(pair[0]);
    start(&v, queues, &dma);
    struct virtio_vsock_hdr hdr = {
                                .src_cid = cpu_to_le64(9),
                                .dst_cid = cpu_to_le64(2),
                                .src_port = cpu_to_le32(5000),
                                .dst_port = cpu_to_le32(444),
                                .type = cpu_to_le16(VIRTIO_VSOCK_TYPE_STREAM),
                                .op = cpu_to_le16(VIRTIO_VSOCK_OP_REQUEST),
                                .buf_alloc = cpu_to_le32(3),
                            },
                            reply;
    char data[16] = {0};
    struct iovec out[] = {{&hdr, sizeof(hdr)}, {"AB", 2}, {"C", 1}};
    struct iovec in[] = {{&reply, sizeof(reply)}, {data, sizeof(data)}};
    VirtioRequest tx = {.queue = 1, .out = out, .out_num = 1};
    VirtioRequest rx = {.queue = 0, .in = in, .in_num = 2};
    uint32_t used;
    if (vsock) {
        assert(virtio_read_config(&v, 0, 8) == 9);
        assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
        assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
        assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_RST);
        hdr.dst_port = cpu_to_le32(1234);
        assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
        assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
        assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_RESPONSE);
        assert(reply.dst_port == hdr.src_port && reply.src_port == hdr.dst_port);
        hdr.op = cpu_to_le16(VIRTIO_VSOCK_OP_RW);
        hdr.len = cpu_to_le32(3);
        tx.out_num = 3;
    } else {
        tx.out++;
        tx.out_num = 2;
        rx.in++;
        rx.in_num = 1;
    }
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_PENDING);
    assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE && !used);
    assert(recv(pair[1], data, 3, MSG_DONTWAIT) == 3 && !memcmp(data, "ABC", 3));
    if (vsock) {
        assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
        assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_CREDIT_UPDATE);
        assert(le32_to_cpu(reply.fwd_cnt) == 3);
    }
    assert(write(pair[1], "abcdef", 6) == 6);
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
    if (vsock) {
        assert(le32_to_cpu(reply.len) == 3 && !memcmp(data, "abc", 3));
        assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_PENDING);
        hdr.op = cpu_to_le16(VIRTIO_VSOCK_OP_CREDIT_UPDATE);
        hdr.len = 0;
        hdr.fwd_cnt = cpu_to_le32(3);
        tx.out_num = 1;
        assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
        assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
        assert(!memcmp(data, "def", 3));
    } else {
        assert(used == 6 && !memcmp(data, "abcdef", 6));
    }
    virtio_set_status(&v, 0);
    virtio_cleanup(&v);
    close(pair[1]);
}

static void test_vsock_shutdown(void) {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    VirtioDevice v;
    VirtioQueue queues[3] = {0};
    DMAAddressSpace dma = {.enabled = true};
    assert(virtio_stream_init(&v, DEVICE_VIRTIO_VSOCK, pair[0], NULL, 9, 1234));
    close(pair[0]);
    start(&v, queues, &dma);

    struct virtio_vsock_hdr hdr = {
                                .src_cid = cpu_to_le64(9),
                                .dst_cid = cpu_to_le64(2),
                                .src_port = cpu_to_le32(5000),
                                .dst_port = cpu_to_le32(1234),
                                .type = cpu_to_le16(VIRTIO_VSOCK_TYPE_STREAM),
                                .op = cpu_to_le16(VIRTIO_VSOCK_OP_REQUEST),
                                .buf_alloc = cpu_to_le32(65536),
                            },
                            reply;
    char data[16] = {0}, payload[3] = {'X', 'Y', 'Z'};
    struct iovec out[] = {{&hdr, sizeof(hdr)}, {NULL, 0}};
    struct iovec in[] = {{&reply, sizeof(reply)}, {data, sizeof(data)}};
    VirtioRequest tx = {.queue = 1, .out = out, .out_num = 1};
    VirtioRequest rx = {.queue = 0, .in = in, .in_num = 2};
    uint32_t used;

    assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
    assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_RESPONSE);

    /* A peer half-close of receive must not reset or close the session:
     * the guest can still transmit while host-to-guest data is held. */
    hdr.op = cpu_to_le16(VIRTIO_VSOCK_OP_SHUTDOWN);
    hdr.len = 0;
    hdr.flags = cpu_to_le32(VIRTIO_VSOCK_SHUTDOWN_RCV);
    assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_PENDING);
    hdr.op = cpu_to_le16(VIRTIO_VSOCK_OP_RW);
    hdr.len = cpu_to_le32(sizeof(payload));
    out[1] = (struct iovec){payload, sizeof(payload)};
    tx.out_num = 2;
    assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE && !used);
    assert(recv(pair[1], data, sizeof(payload), MSG_DONTWAIT) == sizeof(payload));
    assert(!memcmp(data, payload, sizeof(payload)));
    assert(write(pair[1], "abc", 3) == 3);
    /* A credit update may still flow, but the guest has stopped receiving. */
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
    assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    assert(used == sizeof(reply));
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_PENDING);

    /* Shutting down the remaining send direction completes the close. */
    hdr.op = cpu_to_le16(VIRTIO_VSOCK_OP_SHUTDOWN);
    hdr.len = 0;
    hdr.flags = cpu_to_le32(VIRTIO_VSOCK_SHUTDOWN_SEND);
    tx.out_num = 1;
    assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
    assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_RST);

    /* The old stream still had "abc" queued and its write end shut down.
     * A new source port must never inherit either state. */
    hdr.op = cpu_to_le16(VIRTIO_VSOCK_OP_REQUEST);
    hdr.src_port = cpu_to_le32(5001);
    hdr.flags = 0;
    assert(v.ops->request(v.opaque, &tx, &used) == VIRTIO_COMPLETE);
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_COMPLETE);
    assert(le16_to_cpu(reply.op) == VIRTIO_VSOCK_OP_RST && reply.dst_port == hdr.src_port);
    assert(v.ops->request(v.opaque, &rx, &used) == VIRTIO_PENDING);

    virtio_set_status(&v, 0);
    virtio_cleanup(&v);
    close(pair[1]);
}

int main(void) {
    test_stream(false);
    test_stream(true);
    test_vsock_shutdown();
    return 0;
}
