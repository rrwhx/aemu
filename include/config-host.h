#ifndef AEMU_CONFIG_HOST_H
#define AEMU_CONFIG_HOST_H

/* QEMU host capabilities for AEMU's Linux build, including standalone
 * test programs. Optional libraries are scoped to their consumers. */
#define CONFIG_IOVEC
#ifdef __SIZEOF_INT128__
#define CONFIG_INT128
#endif

#endif
