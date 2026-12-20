/* Parse one complete device at a time. MMIO and PCI use the same properties. */
#include "qemu/osdep.h"
#include <limits.h>
#include <arpa/inet.h>
#include "qemu/option-parser.h"
#include "hw/core/platform.h"
#include "net/backend.h"
#include "hw/accel/accelerator.h"

uint64_t emu_size_bytes(const char* size, const char* what) {
    char* end;
    errno = 0;
    unsigned long long n = strtoull(size, &end, 10);
    unsigned shift = *end == 'G' || *end == 'g' ? 30 : 20;
    if (*size < '0' || *size > '9' || !n || errno == ERANGE ||
        n > (SIZE_MAX >> shift) || (*end && (!strchr("MmGg", *end) || end[1]))) {
        emu_option_error("invalid %s size '%s' (expected SIZE[M|G])", what, size);
    }
    return (uint64_t)n << shift;
}

static const struct {
    const char *key, *type, *description;
} properties[PROP_COUNT] = {
    [PROP_FILE] = {"file", "FILE", "disk image (required)"},
    [PROP_FORMAT] = {"format", "auto|raw|qcow2", "image format (default auto)"},
    [PROP_READONLY] = {"readonly", "on|off", "write protection"},
    [PROP_SNAPSHOT] = {"snapshot", "on|off", "temporary overlay (default off)"},
    [PROP_BACKING] = {"backing", "on|off", "allow local QCOW2 backing files (default off)"},
    [PROP_PATH] = {"path", "DIR", "exported host directory (required)"},
    [PROP_MOUNT_TAG] = {"mount_tag", "TAG", "unique guest mount tag (required)"},
    [PROP_BACKEND] = {"backend", "user", "IPv4 and DHCP via libslirp"},
    [PROP_HOST_LOOPBACK] = {"hostloopback", "on|off", "allow guest access to host loopback (default off)"},
    [PROP_HOSTFWD] = {"hostfwd", "RULE", "tcp|udp:HOST:PORT-GUEST:PORT (repeatable, backend=user)"},
    [PROP_FD] = {"fd", "FD", "connected Unix datagram or seqpacket socket"},
    [PROP_PORT] = {"port", "PORT", "host vsock service port on CID 2 (required)"},
    [PROP_GUEST_CID] = {"guest-cid", "CID", "guest context ID (default 3)"},
    [PROP_VRAM] = {"vram", "SIZE[M|G]", "device memory, 512M to 256G (default 512M)"},
    [PROP_SERIAL] = {"serial", "TEXT", "NVMe serial (1-20 letters, digits, . _ -, default per slot)"},
};

#define KEY(p) (1u << (p))

static void list_devices(void) {
    static const char* const headings[DEVICE_CATEGORY_COUNT] = {
        [DEVICE_STORAGE] = "Storage",
        [DEVICE_NETWORK] = "Network",
        [DEVICE_FILESYSTEM] = "Filesystem",
        [DEVICE_MISC] = "Miscellaneous",
        [DEVICE_ACCELERATOR] = "Accelerator",
        [DEVICE_TEST] = "Test",
    };
    for (DeviceCategory group = 0; group < DEVICE_CATEGORY_COUNT; group++) {
        printf("%s devices:\n", headings[group]);
        for (DeviceKind kind = DEVICE_NONE + 1; kind < DEVICE_KIND_COUNT; kind++) {
            const DeviceModel* model = &device_models[kind];
            for (DeviceBus bus = 0; bus < DEVICE_BUS_COUNT; bus++) {
                const DeviceInterface* iface = &model->bus[bus];
                DeviceCategory category = iface->test_for ? DEVICE_TEST : model->category;
                if (iface->name && category == group) {
                    printf("  %-21s %s\n", iface->name, iface->description);
                }
            }
        }
    }
    puts("Use -device MODEL,help for properties. Each bus follows command-line order.\n"
         "The -mmio suffix selects a platform device. PCI devices can expose MMIO through BARs.");
}

static void model_help(DeviceKind kind, DeviceBus bus) {
    const DeviceModel* model = &device_models[kind];
    const DeviceInterface* iface = &model->bus[bus];
    const char* name = iface->name;
    unsigned keys = model->properties;
    printf("%s options (%s)\n  %s\n", name, bus == DEVICE_BUS_PCI ? "PCI" : "MMIO",
           iface->description);
    if (iface->test_for) {
        printf("  Uses AEMU command registers. For the vendor driver, use -device %s.\n",
               iface->test_for->name);
    }
    if (!keys) {
        puts("  This device takes no properties.");
        return;
    }
    bool stream = kind == DEVICE_VIRTIO_CONSOLE || kind == DEVICE_VIRTIO_VSOCK;
    if (stream) {
        puts("  Specify either fd=FD or path=SOCKET.");
        if (kind == DEVICE_VIRTIO_VSOCK) {
            puts("  fd= serves one connection. Use path= to allow reconnections.");
        }
    }
    if (kind == DEVICE_VIRTIO_NET) {
        if (net_slirp_available()) {
            puts("  Specify either backend=user or fd=FD.");
            puts("  Example: backend=user,hostfwd=tcp:127.0.0.1:2222-:22");
            puts("  UDP replies to local clients require hostloopback=on.");
        } else {
            keys &= ~(KEY(PROP_BACKEND) | KEY(PROP_HOSTFWD) | KEY(PROP_HOST_LOOPBACK));
            puts("  This build requires fd=FD.");
        }
    }
    for (int i = 0; i < PROP_COUNT; i++) {
        if (keys & KEY(i)) {
            char label[40];
            snprintf(label, sizeof(label), "%s=%s", properties[i].key, properties[i].type);
            if (stream && i == PROP_PATH) {
                snprintf(label, sizeof(label), "path=SOCKET");
            }
            const char* description = stream && i == PROP_FD ? "connected Unix stream socket" : stream && i == PROP_PATH ? "listening Unix stream socket"
                                                                                                                         : properties[i].description;
            printf("  %-25s %s\n", label, description);
        }
    }
    if (keys & KEY(PROP_READONLY)) {
        printf("  readonly defaults to %s. Use ',,' for a comma in a path.\n",
               keys & KEY(PROP_PATH) ? "on" : "off");
    }
    if (stream) {
        printf("  -device %s,path=guest.sock%s\n", name, kind == DEVICE_VIRTIO_VSOCK ? ",port=1024" : "");
    } else if (keys & KEY(PROP_FILE)) {
        puts("  snapshot=on conflicts with readonly=on. backing=on excludes format=raw.");
        printf("  -device %s,file=disk.raw,format=raw\n", name);
    } else if (keys & KEY(PROP_PATH)) {
        printf("  -device %s,path=share,mount_tag=src\n", name);
    } else if (keys & KEY(PROP_VRAM)) {
        printf("  -device %s,vram=2G\n", name);
    } else {
        printf("  -device %s,%s\n", name, net_slirp_available() ? "backend=user" : "fd=3");
    }
}

#define NAME_CHARS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-"

typedef struct Properties {
    char* storage;
    NetForward* forwards;
    const char* value[PROP_COUNT];
} Properties;

static char* copy_arg(const char* arg) {
    char* copy = strdup(arg);
    if (!copy) {
        perror("device options");
        exit(EXIT_FAILURE);
    }
    return copy;
}

/* Decode doubled commas in place, without splitting a path into properties. */
static char* next_key(char* value) {
    char* out = value;
    while (*value) {
        if (*value == ',') {
            if (value[1] != ',') {
                *out = '\0';
                return value + 1;
            }
            value++;
        }
        *out++ = *value++;
    }
    *out = '\0';
    return NULL;
}

static uint32_t parse_number(const char* arg, uint32_t min, uint32_t max, const char* key) {
    char* end;
    errno = 0;
    unsigned long n = strtoul(arg, &end, 10);
    if (*arg < '0' || *arg > '9' || *end || errno || n < min || n > max) {
        emu_option_error("invalid %s '%s' (expected %u to %u)", key, arg, min, max);
    }
    return n;
}

static uint16_t forward_endpoint(char* text, struct in_addr* addr, uint32_t fallback) {
    char* port = strchr(text, ':');
    if (!port) {
        emu_option_error("hostfwd expects [IPv4]:PORT");
    }
    *port++ = 0;
    addr->s_addr = htonl(fallback);
    if (*text && inet_pton(AF_INET, text, addr) != 1) {
        emu_option_error("invalid hostfwd IPv4 address '%s'", text);
    }
    return parse_number(port, 1, UINT16_MAX, "hostfwd port");
}

static void add_forward(Properties* p, char* value) {
    bool udp = !strncmp(value, "udp:", 4);
    char* guest = strchr(value, '-');
    if (!guest || (!udp && strncmp(value, "tcp:", 4))) {
        emu_option_error("hostfwd expects tcp|udp:HOST:PORT-GUEST:PORT");
    }
    *guest++ = 0;
    NetForward rule = {.udp = udp, .next = p->forwards};
    rule.host_port = forward_endpoint(value + 4, &rule.host, INADDR_LOOPBACK);
    rule.guest_port = forward_endpoint(guest, &rule.guest, NET_SLIRP_GUEST);
    p->forwards = malloc(sizeof(rule));
    if (!p->forwards) {
        perror("hostfwd");
        exit(EXIT_FAILURE);
    }
    *p->forwards = rule;
}

static Properties parse_properties(const char* name, const char* arg, unsigned allowed) {
    Properties p = {.storage = arg ? copy_arg(arg) : NULL};
    for (char* key = p.storage; key;) {
        char* sep = key + strcspn(key, "=,");
        if (sep == key || *sep != '=') {
            emu_option_error("%s expects comma-separated key=value options", name);
        }
        *sep = '\0';
        unsigned i = 0;
        while (i < PROP_COUNT && strcmp(key, properties[i].key)) {
            i++;
        }
        if (i == PROP_COUNT || !(allowed & KEY(i))) {
            emu_option_error("%s has unknown key '%s'", name, key);
        }
        if (p.value[i]) {
            emu_option_error("%s has duplicate key '%s'", name, key);
        }
        char* value = sep + 1;
        key = next_key(value);
        if (!*value) {
            emu_option_error("%s requires a value for '%s'", name, properties[i].key);
        }
        if (i == PROP_HOSTFWD) {
            add_forward(&p, value);
        } else {
            p.value[i] = value;
        }
    }
    return p;
}

static const char* required(const Properties* p, DeviceProperty key, const char* name) {
    if (!p->value[key]) {
        emu_option_error("%s requires %s=", name, properties[key].key);
    }
    return p->value[key];
}

static bool on_off(const Properties* p, DeviceProperty key, const char* name, bool fallback) {
    const char* value = p->value[key];
    if (!value) {
        return fallback;
    }
    if (!strcmp(value, "on")) {
        return true;
    }
    if (!strcmp(value, "off")) {
        return false;
    }
    emu_option_error("%s expects %s=on or %s=off", name, properties[key].key, properties[key].key);
}

static int network_fd(const Properties* p, const char* name) {
    const char* fd = p->value[PROP_FD];
    if (p->value[PROP_BACKEND]) {
        if (fd || strcmp(p->value[PROP_BACKEND], "user")) {
            emu_option_error("%s expects either backend=user or fd=FD", name);
        }
        if (!net_slirp_available()) {
            emu_option_error("%s requires libslirp for backend=user", name);
        }
        return -1;
    }
    if (!fd) {
        emu_option_error("%s requires %sfd=FD", name, net_slirp_available() ? "backend=user or " : "");
    }
    char* end;
    errno = 0;
    long number = strtol(fd, &end, 10);
    if (*fd < '0' || *fd > '9' || *end || errno || number > INT_MAX) {
        emu_option_error("%s expects fd=FD with a nonnegative descriptor", name);
    }
    return number;
}

static void configure_disk(DeviceConfig* config, const Properties* p, const char* name) {
    config->path = copy_arg(required(p, PROP_FILE, name));
    config->readonly = on_off(p, PROP_READONLY, name, false);
    const char* format = p->value[PROP_FORMAT];
    if (!format || !strcmp(format, "auto")) {
        config->format = BLOCK_AUTO;
    } else if (!strcmp(format, "raw")) {
        config->format = BLOCK_RAW;
    } else if (!strcmp(format, "qcow2")) {
        config->format = BLOCK_QCOW2;
    } else {
        emu_option_error("%s expects format=auto, raw or qcow2", name);
    }
    config->snapshot = on_off(p, PROP_SNAPSHOT, name, false);
    config->backing = on_off(p, PROP_BACKING, name, false);
    if (config->readonly && config->snapshot) {
        emu_option_error("%s cannot combine readonly=on and snapshot=on", name);
    }
    if (config->format == BLOCK_RAW && config->backing) {
        emu_option_error("%s cannot combine format=raw and backing=on", name);
    }
    const char* serial = p->value[PROP_SERIAL];
    if (serial) {
        size_t len = strlen(serial);
        if (len >= sizeof(config->serial) || strspn(serial, NAME_CHARS) != len) {
            emu_option_error("%s expects serial= with 1-20 letters, digits, '.', '_' or '-'", name);
        }
        memcpy(config->serial, serial, len + 1);
    }
}

static void set_tag(const DeviceOptions* opts, DeviceConfig* config, const char* tag) {
    size_t len = strlen(tag);
    if (len > VIRTIO_9P_TAG_MAX || !strcmp(tag, ".") || !strcmp(tag, "..") ||
        strspn(tag, NAME_CHARS) != len) {
        emu_option_error("invalid VirtIO 9p mount tag '%s'", tag);
    }
    for (unsigned i = 0; i < opts->mmio_count + opts->pci_count; i++) {
        const DeviceConfig* other = i < opts->mmio_count ? &opts->mmio[i] : &opts->pci[i - opts->mmio_count];
        if (other->kind == DEVICE_VIRTIO_9P && !strcmp(other->tag, tag)) {
            emu_option_error("duplicate VirtIO 9p mount tag '%s'", tag);
        }
    }
    memcpy(config->tag, tag, len + 1);
}

static DeviceConfig* new_device(DeviceOptions* opts, DeviceBus bus) {
    if (bus == DEVICE_BUS_PCI) {
        if (opts->pci_count == PCI_MAX_FUNCTIONS) {
            emu_option_error("too many PCI devices (maximum %u)", PCI_MAX_FUNCTIONS);
        }
        return &opts->pci[opts->pci_count++];
    }
    if (opts->mmio_count == PLATFORM_MAX_DEVICES) {
        emu_option_error("too many VirtIO devices or accelerators (maximum %u)", PLATFORM_MAX_DEVICES);
    }
    return &opts->mmio[opts->mmio_count++];
}

static void add_device(DeviceOptions* opts, DeviceKind kind, DeviceBus bus,
                       const char* name, const char* args) {
    unsigned keys = device_models[kind].properties;
    if (args && !keys) {
        emu_option_error("%s takes no properties", name);
    }
    DeviceConfig* config = new_device(opts, bus);
    config->kind = kind;
    if (!keys) {
        return;
    }
    Properties p = parse_properties(name, args, keys);
    switch (kind) {
    case DEVICE_GB100:
        if (p.value[PROP_VRAM]) {
            uint64_t size = emu_size_bytes(p.value[PROP_VRAM], "VRAM");
            if (!gb100_valid_vram_size(size)) {
                emu_option_error("%s expects vram=512M to 256G", name);
            }
            config->accel.vram_size = size;
        }
        break;
    case DEVICE_VIRTIO_NET:
        if (p.forwards && !p.value[PROP_BACKEND]) {
            emu_option_error("hostfwd requires backend=user");
        }
        if (p.value[PROP_HOST_LOOPBACK] && !p.value[PROP_BACKEND]) {
            emu_option_error("hostloopback requires backend=user");
        }
        config->net = (NetOptions){
            .fd = network_fd(&p, name),
            .forwards = p.forwards,
            .host_loopback = on_off(&p, PROP_HOST_LOOPBACK, name, false),
        };
        for (const NetForward* rule = p.forwards; rule; rule = rule->next) {
            if (rule->udp && !config->net.host_loopback &&
                (ntohl(rule->host.s_addr) >> 24) == 127) {
                emu_option_error("UDP hostfwd on loopback requires hostloopback=on");
            }
        }
        break;
    case DEVICE_VIRTIO_CONSOLE:
    case DEVICE_VIRTIO_VSOCK:
        if (!!p.value[PROP_FD] == !!p.value[PROP_PATH]) {
            emu_option_error("%s expects either fd=FD or path=SOCKET", name);
        }
        config->fd = -1;
        if (p.value[PROP_PATH]) {
            config->path = copy_arg(p.value[PROP_PATH]);
        } else {
            config->fd = parse_number(p.value[PROP_FD], 0, INT_MAX, "fd");
        }
        if (kind == DEVICE_VIRTIO_VSOCK) {
            config->port = parse_number(required(&p, PROP_PORT, name), 1, UINT32_MAX - 1, "port");
            config->cid = p.value[PROP_GUEST_CID] ? parse_number(p.value[PROP_GUEST_CID], 3, UINT32_MAX - 1, "guest-cid") : 3;
        }
        break;
    case DEVICE_VIRTIO_9P:
        config->path = copy_arg(required(&p, PROP_PATH, name));
        config->readonly = on_off(&p, PROP_READONLY, name, true);
        set_tag(opts, config, required(&p, PROP_MOUNT_TAG, name));
        break;
    case DEVICE_NVME:
    case DEVICE_VIRTIO_BLK:
        configure_disk(config, &p, name);
        break;
    default:
        g_assert_not_reached();
    }
    free(p.storage);
}

static bool help_requested(const char* arg) {
    return arg && (!strcmp(arg, "help") || !strcmp(arg, "?"));
}

void emu_device_option(DeviceOptions* opts, const char* arg) {
    if (help_requested(arg)) {
        list_devices();
        exit(0);
    }
    if (!strncmp(arg, "driver=", 7)) {
        arg += 7;
    }
    size_t len = strcspn(arg, ",");
    const char* args = arg[len] ? arg + len + 1 : NULL;
    for (DeviceKind kind = DEVICE_NONE + 1; kind < DEVICE_KIND_COUNT; kind++) {
        for (DeviceBus bus = 0; bus < DEVICE_BUS_COUNT; bus++) {
            const char* name = device_name(kind, bus);
            if (name && strlen(name) == len && !strncmp(arg, name, len)) {
                if (help_requested(args)) {
                    model_help(kind, bus);
                    exit(0);
                }
                add_device(opts, kind, bus, name, args);
                return;
            }
        }
    }
    emu_option_error("unknown device '%.*s' (see -device help)", (int)len, arg);
}

/* Report the parsed configuration, including selected defaults. Live bus
 * addresses and interrupt state are reported by info qtree and info irq. */
static void dump_network(FILE* out, const NetOptions* net) {
    if (net->fd >= 0) {
        fprintf(out, " fd=%d", net->fd);
        return;
    }
    fprintf(out, " backend=user hostloopback=%s", net->host_loopback ? "on" : "off");
    for (const NetForward* rule = net->forwards; rule; rule = rule->next) {
        char host[INET_ADDRSTRLEN], guest[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &rule->host, host, sizeof(host));
        inet_ntop(AF_INET, &rule->guest, guest, sizeof(guest));
        fprintf(out, " hostfwd=%s:%s:%u-%s:%u", rule->udp ? "udp" : "tcp",
                host, rule->host_port, guest, rule->guest_port);
    }
}

void emu_dump_devices(const DeviceOptions* opts, FILE* out, DeviceCategory category) {
    static const char* const format[] = {
        [BLOCK_AUTO] = "auto",
        [BLOCK_RAW] = "raw",
        [BLOCK_QCOW2] = "qcow2",
    };
    bool found = false;
    for (unsigned bus = 0; bus < DEVICE_BUS_COUNT; bus++) {
        const DeviceConfig* devices = bus == DEVICE_BUS_PCI ? opts->pci : opts->mmio;
        unsigned count = bus == DEVICE_BUS_PCI ? opts->pci_count : opts->mmio_count;
        for (unsigned i = 0; i < count; i++) {
            const DeviceConfig* dev = &devices[i];
            DeviceCategory kind = device_models[dev->kind].category;
            if (category != DEVICE_CATEGORY_COUNT && category != kind) {
                continue;
            }
            found = true;
            fprintf(out, "%s[%u] %s", bus == DEVICE_BUS_PCI ? "pci" : "mmio",
                    i, device_name(dev->kind, bus));
            if (kind == DEVICE_STORAGE) {
                fprintf(out, " file=%s format=%s readonly=%s snapshot=%s backing=%s",
                        dev->path, format[dev->format], dev->readonly ? "on" : "off",
                        dev->snapshot ? "on" : "off", dev->backing ? "on" : "off");
            } else if (kind == DEVICE_NETWORK) {
                dump_network(out, &dev->net);
            }
            fputc('\n', out);
        }
    }
    if (!found && category != DEVICE_CATEGORY_COUNT) {
        fprintf(out, "No %s devices configured\n", category == DEVICE_STORAGE ? "block" : "network");
    }
}
