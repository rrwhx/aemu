# Host CUDA, direct submissions and the GB100 driver use one SM100 engine.
sm100_sources := $(addprefix hw/accel/b200/,engine.c cubin.c qmd.c sass.c alu.c memory.c \
                  tensor.c matrix.c transfer.c texture.c capture.c snapshot.c)
gb100_sources := $(addprefix hw/accel/b200/,gb100.c mmu.c fault.c irq.c copy.c channel.c \
                  mme.c queue.c scheduler.c semaphore.c gsp.c rm.c rm-objects.c rm-events.c)
ethos_sources := hw/accel/ethos-u65.c hw/accel/ethos-u65/kernel.c hw/accel/ethos-u65/mlw.c
accelerator_sources := hw/accel/accelerator.c hw/accel/attach.c \
                       hw/accel/wormhole.c hw/accel/wormhole-pci.c \
                       $(sm100_sources) hw/accel/b200/pci.c $(gb100_sources) \
                       hw/accel/mi300x.c hw/accel/mi300x-pci.c hw/accel/mi300x/discovery.c \
                       $(ethos_sources)

# Standalone engine users also need the DMA, timer and floating-point helpers.
sm100_objects := $(addprefix $(common_objdir)/,hw/accel/accelerator.o \
    $(sm100_sources:.c=.o) \
    hw/core/clock.o hw/core/dma.o hw/core/device-timer.o $(core_hw_sources:.c=.o) \
    fpu/softfloat.o fpu/interp-float.o)
