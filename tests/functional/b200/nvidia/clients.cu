/* Two independent CUDA clients on one physical function. No CUDA
 * operation runs in the parent before the fork. */
#include "driverCheck.cuh"
#include <sys/wait.h>
#include <unistd.h>

static void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "Client %d failed at %s\n", getpid(), what);
        std::exit(1);
    }
}

__global__ void step(unsigned* word) {
    ++*word;
}

__global__ void fail() {
    asm volatile("trap;");
}

static void run(unsigned* word, unsigned expected) {
    unsigned actual;
    step<<<1, 1>>>(word);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpy(&actual, word, sizeof(actual), cudaMemcpyDeviceToHost));
    require(actual == expected, "isolated memory");
    std::printf("Client pid=%d value=%u\n", getpid(), actual);
}

static void signal_peer(int fd) {
    require(write(fd, "!", 1) == 1, "signal");
}

static void wait_peer(int fd) {
    char token;
    require(read(fd, &token, 1) == 1 && token == '!', "receive");
}

static void reap(pid_t pid) {
    int status;
    require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status), "child");
}

/* Run the packaged NVML client in a third process. A zero exit status
 * alone says nothing about process accounting. Check both PIDs. */
static void query(pid_t child) {
    int output[2];
    require(!pipe(output), "query pipe");
    pid_t pid = fork();
    require(pid >= 0, "query fork");
    if (pid == 0) {
        close(output[0]);
        if (dup2(output[1], STDOUT_FILENO) < 0) {
            _exit(126);
        }
        close(output[1]);
        execl("/nvidia-smi", "nvidia-smi", "--query-compute-apps=pid,used_gpu_memory",
              "--format=csv,noheader,nounits", (char*)nullptr);
        _exit(127);
    }
    close(output[1]);
    FILE* file = fdopen(output[0], "r");
    require(file, "read query");
    unsigned rows = 0;
    bool parent_seen = false, child_seen = false;
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        int process;
        unsigned mib;
        require(std::sscanf(line, "%d, %u", &process, &mib) == 2, "query format");
        bool parent = process == getpid();
        require((parent || (child && process == child)) && mib >= (parent ? 32u : 16u),
                "process memory");
        std::printf("NVML pid=%d memory=%u MiB\n", process, mib);
        parent_seen |= parent;
        child_seen |= !parent;
        ++rows;
    }
    require(!std::ferror(file) && !std::fclose(file), "close query");
    reap(pid);
    require(parent_seen && child_seen == (child != 0) && rows == (child ? 2 : 1), "live clients");
}

static void test_context(unsigned* primary) {
    CUcontext original, secondary, popped;
    DRIVER_CHECK(cuCtxGetCurrent(&original));
    DRIVER_CHECK(cuCtxCreate_v4(&secondary, nullptr, 0, 0));
    unsigned* word;
    CUDA_CHECK(cudaMalloc(&word, sizeof(*word)));
    CUDA_CHECK(cudaMemset(word, 0, sizeof(*word)));
    run(word, 1);
    DRIVER_CHECK(cuCtxPopCurrent(&popped));
    require(popped == secondary, "secondary context");
    run(primary, 103);
    DRIVER_CHECK(cuCtxPushCurrent(secondary));
    run(word, 2);
    CUDA_CHECK(cudaFree(word));
    DRIVER_CHECK(cuCtxDestroy(secondary));
    DRIVER_CHECK(cuCtxGetCurrent(&popped));
    require(popped == original, "restored primary context");
    std::puts("Context switch passed");
}

int main() {
    std::setbuf(stdout, nullptr);
    int ready[2], proceed[2];
    require(!pipe(ready) && !pipe(proceed), "pipes");
    pid_t pid = fork();
    require(pid >= 0, "fork");
    bool child = pid == 0;
    close(ready[child ? 0 : 1]);
    close(proceed[child ? 1 : 0]);

    CUDA_CHECK(cudaSetDevice(0));
    unsigned* word;
    unsigned seed = child ? 43 : 101;
    CUDA_CHECK(cudaMalloc(&word, child ? 16u << 20 : 32u << 20));
    CUDA_CHECK(cudaMemcpy(word, &seed, sizeof(seed), cudaMemcpyHostToDevice));
    std::printf("Ready pid=%d pointer=%p\n", getpid(), static_cast<void*>(word));
    if (child) {
        run(word, seed + 1);
        signal_peer(ready[1]);
        wait_peer(proceed[0]);
        run(word, seed + 2);
        fail<<<1, 1>>>();
        CUDA_CHECK(cudaGetLastError());
        require(cudaDeviceSynchronize() == cudaErrorLaunchFailure, "child trap");
        std::puts("Child trap observed");
        _exit(0);
    }

    wait_peer(ready[0]);
    run(word, seed + 1);
    std::puts("Both clients live");
    query(pid);
    test_context(word);
    signal_peer(proceed[1]);
    reap(pid);
    run(word, seed + 3);
    std::puts("Parent survived");
    query(0);
    CUDA_CHECK(cudaFree(word));
    CUDA_CHECK(cudaDeviceReset());
    std::puts("Concurrent clients passed");
}
