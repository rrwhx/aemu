#ifndef AEMU_EXEC_CPU_CONTAINER_H
#define AEMU_EXEC_CPU_CONTAINER_H

/* Include after the target defines ArchCPU. As in QEMU, the parent and
 * environment share one allocation and have a fixed relative offset. */
_Static_assert(offsetof(ArchCPU, parent_obj) == 0, "CPUState must be first");
_Static_assert(offsetof(ArchCPU, env) == sizeof(CPUState), "env must follow CPUState");

/* Preserve const in both directions for inspection and feature queries. */
#define env_archcpu(e) _Generic((e),                \
    CPUArchState*: container_of((e), ArchCPU, env), \
    const CPUArchState*: container_of((e), const ArchCPU, env))

static inline CPUState* env_cpu(CPUArchState* env) {
    return &env_archcpu(env)->parent_obj;
}

#define cpu_env(cpu) _Generic((cpu),    \
    CPUState*: &((ArchCPU*)(cpu))->env, \
    const CPUState*: &((const ArchCPU*)(cpu))->env)

#endif
