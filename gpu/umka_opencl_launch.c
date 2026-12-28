#define __USE_MINGW_ANSI_STDIO 1

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
#else
    #include <dlfcn.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "umka_opencl.h"


// The part of CL/cl.h in use. All values are fixed by the OpenCL ABI
#ifdef _WIN32
    #define CL_API_CALL __stdcall
#else
    #define CL_API_CALL
#endif

typedef int32_t  cl_int;
typedef int64_t  cl_long;
typedef uint32_t cl_uint, cl_bool, cl_device_info, cl_program_build_info, cl_kernel_work_group_info;
typedef uint64_t cl_device_type, cl_device_fp_config, cl_command_queue_properties, cl_mem_flags, cl_map_flags;
typedef intptr_t cl_context_properties;

typedef struct _cl_platform_id   *cl_platform_id;
typedef struct _cl_device_id     *cl_device_id;
typedef struct _cl_context       *cl_context;
typedef struct _cl_command_queue *cl_command_queue;
typedef struct _cl_mem           *cl_mem;
typedef struct _cl_program       *cl_program;
typedef struct _cl_kernel        *cl_kernel;
typedef struct _cl_event         *cl_event;

#define CL_SUCCESS                      0
#define CL_OUT_OF_HOST_MEMORY           -6
#define CL_FALSE                        0
#define CL_TRUE                         1

#define CL_DEVICE_TYPE_GPU              (1 << 2)
#define CL_DEVICE_TYPE_ALL              0xFFFFFFFF
#define CL_DEVICE_TYPE                  0x1000
#define CL_DEVICE_MAX_COMPUTE_UNITS     0x1002
#define CL_DEVICE_MAX_CLOCK_FREQUENCY   0x100C
#define CL_DEVICE_NAME                  0x102B
#define CL_DEVICE_DOUBLE_FP_CONFIG      0x1032
#define CL_DEVICE_HOST_UNIFIED_MEMORY   0x1035
#define CL_CONTEXT_PLATFORM             0x1084

#define CL_MEM_READ_WRITE               (1 << 0)
#define CL_MEM_WRITE_ONLY               (1 << 1)
#define CL_MEM_READ_ONLY                (1 << 2)
#define CL_MEM_USE_HOST_PTR             (1 << 3)
#define CL_MEM_COPY_HOST_PTR            (1 << 5)
#define CL_MAP_READ                     (1 << 0)

#define CL_PROGRAM_BUILD_LOG            0x1183
#define CL_KERNEL_WORK_GROUP_SIZE       0x11B0


// Launches kernels on the device. They are translated at the first launch. OpenCL is loaded at the first launch too: if it is
// missing or there is no device, gpu::apply runs kernels on the VM

static const char *gpuModuleSource =
    "type Kernel* = fn (i: int)\n"
    "\n"
    "fn openclLaunch(n: int, k: Kernel): bool\n"
    "fn openclSource(k: Kernel): str\n"
    "fn openclDevice(): str\n"
    "\n"
    "// Calls k(i) for i = 0...n-1 in parallel, so the calls must not depend on each other\n"
    "fn apply*(n: int, k: Kernel) {\n"
    "    if !openclLaunch(n, k) {\n"
    "        for i := 0; i < n; i++ {\n"
    "            k(i)\n"
    "        }\n"
    "    }\n"
    "}\n"
    "\n"
    "// OpenCL C translation of k\n"
    "fn source*(k: Kernel): str {\n"
    "    return openclSource(k)\n"
    "}\n"
    "\n"
    "// Device that runs kernels, or \"\" if they run on the VM\n"
    "fn device*(): str {\n"
    "    return openclDevice()\n"
    "}\n";


// Run-time checks of the VM and its wrapping integer arithmetic. The first failed check is reported in the error buffer: line, kind, details.
// Dynamic array lengths are -1 for null data and -2 for null pointers
static const char *preamble =
    "#ifdef UMKA_FP64\n"
    "#pragma OPENCL EXTENSION cl_khr_fp64 : enable\n"
    "typedef double umka_real;\n"
    "#define UMKA_R(x) x\n"
    "#else\n"
    "typedef float umka_real;\n"
    "#define UMKA_R(x) x##f\n"
    "#endif\n"
    "\n"
    "enum {UMKA_ERR_INDEX = 1, UMKA_ERR_DIV, UMKA_ERR_OVERFLOW, UMKA_ERR_DOMAIN, UMKA_ERR_NULL, UMKA_ERR_PTR};\n"
    "enum {UMKA_TYPE_NONE, UMKA_TYPE_INT8, UMKA_TYPE_INT16, UMKA_TYPE_INT32, UMKA_TYPE_INT, UMKA_TYPE_UINT8, UMKA_TYPE_UINT16,\n"
    "      UMKA_TYPE_UINT32, UMKA_TYPE_UINT, UMKA_TYPE_BOOL, UMKA_TYPE_CHAR, UMKA_TYPE_REAL32, UMKA_TYPE_REAL};\n"
    "enum {UMKA_FN_NONE, UMKA_FN_SQRT, UMKA_FN_LOG, UMKA_FN_ATAN2, UMKA_FN_ABS};\n"
    "\n"
    "#define UMKA_AT(line) line, umka_error, &umka_failed\n"
    "#define UMKA_INDEX(index, array, line) umka_index(index, umka_len_##array, UMKA_AT(line))\n"
    "#define UMKA_LEN(array, line) umka_len(umka_len_##array, UMKA_AT(line))\n"
    "#define UMKA_PTR(array, line) umka_ptr(umka_len_##array, UMKA_AT(line))\n"
    "#define UMKA_RANGE(x, min, max, type, line) umka_range(x, min, max, UMKA_TYPE_##type, UMKA_AT(line))\n"
    "#define UMKA_REAL32(x, line) umka_range_real32(x, UMKA_AT(line))\n"
    "#define UMKA_REAL(x, line) umka_range_real(x, UMKA_AT(line))\n"
    "#define UMKA_DIV(a, b, line) umka_div(a, b, UMKA_AT(line))\n"
    "#define UMKA_MOD(a, b, line) umka_mod(a, b, UMKA_AT(line))\n"
    "#define UMKA_UDIV(a, b, line) umka_udiv(a, b, UMKA_AT(line))\n"
    "#define UMKA_UMOD(a, b, line) umka_umod(a, b, UMKA_AT(line))\n"
    "#define UMKA_FDIV(a, b, line) umka_fdiv(a, b, UMKA_AT(line))\n"
    "#define UMKA_FMOD(a, b, line) umka_fmod(a, b, UMKA_AT(line))\n"
    "#define UMKA_RDIV(a, b, line) umka_rdiv(a, b, UMKA_AT(line))\n"
    "#define UMKA_RMOD(a, b, line) umka_rmod(a, b, UMKA_AT(line))\n"
    "#define UMKA_SQRT(x, line) umka_sqrt(x, UMKA_AT(line))\n"
    "#define UMKA_LOG(x, line) umka_log(x, UMKA_AT(line))\n"
    "#define UMKA_ATAN2(y, x, line) umka_atan2(y, x, UMKA_AT(line))\n"
    "#define UMKA_ABS(x, line) umka_abs(x, UMKA_AT(line))\n"
    "#define UMKA_TO_INT(x, line) umka_to_int(x, UMKA_AT(line))\n"
    "\n"
    "#define UMKA_ADD(a, b) ((long)((ulong)(a) + (ulong)(b)))\n"
    "#define UMKA_SUB(a, b) ((long)((ulong)(a) - (ulong)(b)))\n"
    "#define UMKA_MUL(a, b) ((long)((ulong)(a) * (ulong)(b)))\n"
    "#define UMKA_SHL(a, b) ((long)((ulong)(a) << (b)))\n"
    "#define UMKA_NEG(a) ((long)(0UL - (ulong)(a)))\n"
    "\n"
    "// Some drivers miscompile inlined 64-bit divisions of operands with known ranges\n"
    "#define UMKA_NOINLINE __attribute__((noinline))\n"
    "#define UMKA_AT_PARAMS int line, global long *error, int *failed\n"
    "#define UMKA_FAIL(kind, a, b) umka_fail(kind, a, b, line, error, failed)\n"
    "\n"
    "void umka_fail(long kind, long a, long b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    *failed = 1;\n"
    "    if (atomic_cmpxchg((volatile global int *)error, 0, line) == 0)\n"
    "    {\n"
    "        error[1] = kind;\n"
    "        error[2] = a;\n"
    "        error[3] = b;\n"
    "    }\n"
    "}\n"
    "\n"
    "long umka_index(long index, long len, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (index >= 0 && index < len)\n"
    "        return index;\n"
    "    if (len < 0)\n"
    "        UMKA_FAIL(UMKA_ERR_NULL, 0, 0);\n"
    "    else\n"
    "        UMKA_FAIL(UMKA_ERR_INDEX, index, len);\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "long umka_len(long len, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (len >= 0)\n"
    "        return len;\n"
    "    if (len < -1)\n"
    "        UMKA_FAIL(UMKA_ERR_NULL, 0, 0);\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "void umka_ptr(long len, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (len < -1)\n"
    "        UMKA_FAIL(UMKA_ERR_PTR, 0, 0);\n"
    "}\n"
    "\n"
    "long umka_range(long x, long min, long max, int type, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (x < min || x > max)\n"
    "        UMKA_FAIL(UMKA_ERR_OVERFLOW, type, 0);\n"
    "    return x;\n"
    "}\n"
    "\n"
    "float umka_range_real32(umka_real x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (fabs(x) > FLT_MAX)\n"
    "        UMKA_FAIL(UMKA_ERR_OVERFLOW, UMKA_TYPE_REAL32, 0);\n"
    "    return x;\n"
    "}\n"
    "\n"
    "umka_real umka_range_real(umka_real x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (isinf(x))\n"
    "        UMKA_FAIL(UMKA_ERR_OVERFLOW, UMKA_TYPE_REAL, 0);\n"
    "    return x;\n"
    "}\n"
    "\n"
    "UMKA_NOINLINE long umka_div(long a, long b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    else if (a == LONG_MIN && b == -1)\n"
    "        UMKA_FAIL(UMKA_ERR_OVERFLOW, UMKA_TYPE_INT, 0);\n"
    "    else\n"
    "        return a / b;\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "UMKA_NOINLINE long umka_mod(long a, long b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    else if (a == LONG_MIN && b == -1)\n"
    "        UMKA_FAIL(UMKA_ERR_OVERFLOW, UMKA_TYPE_INT, 0);\n"
    "    else\n"
    "        return a % b;\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "UMKA_NOINLINE ulong umka_udiv(ulong a, ulong b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b != 0)\n"
    "        return a / b;\n"
    "    UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "UMKA_NOINLINE ulong umka_umod(ulong a, ulong b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b != 0)\n"
    "        return a % b;\n"
    "    UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "float umka_fdiv(float a, float b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    return a / b;\n"
    "}\n"
    "\n"
    "float umka_fmod(float a, float b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    return fmod(a, b);\n"
    "}\n"
    "\n"
    "umka_real umka_rdiv(umka_real a, umka_real b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    return a / b;\n"
    "}\n"
    "\n"
    "umka_real umka_rmod(umka_real a, umka_real b, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (b == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DIV, 0, 0);\n"
    "    return fmod(a, b);\n"
    "}\n"
    "\n"
    "umka_real umka_sqrt(umka_real x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (x < 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DOMAIN, UMKA_FN_SQRT, 0);\n"
    "    return sqrt(x);\n"
    "}\n"
    "\n"
    "umka_real umka_log(umka_real x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (x <= 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DOMAIN, UMKA_FN_LOG, 0);\n"
    "    return log(x);\n"
    "}\n"
    "\n"
    "umka_real umka_atan2(umka_real y, umka_real x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (x == 0 && y == 0)\n"
    "        UMKA_FAIL(UMKA_ERR_DOMAIN, UMKA_FN_ATAN2, 0);\n"
    "    return atan2(y, x);\n"
    "}\n"
    "\n"
    "long umka_to_int(umka_real x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (x >= -UMKA_R(9223372036854775808.0) && x < UMKA_R(9223372036854775808.0))\n"
    "        return (long)x;\n"
    "    UMKA_FAIL(UMKA_ERR_OVERFLOW, UMKA_TYPE_INT, 0);\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "long umka_abs(long x, UMKA_AT_PARAMS)\n"
    "{\n"
    "    if (x == LONG_MIN)\n"
    "        UMKA_FAIL(UMKA_ERR_DOMAIN, UMKA_FN_ABS, 0);\n"
    "    return x < 0 ? -x : x;\n"
    "}\n"
    "\n";


enum {ERROR_INDEX = 1, ERROR_DIV, ERROR_OVERFLOW, ERROR_DOMAIN, ERROR_NULL, ERROR_PTR};

// As in the preamble
static const TypeKind checkedTypes[] = {TYPE_NONE, TYPE_INT8, TYPE_INT16, TYPE_INT32, TYPE_INT, TYPE_UINT8, TYPE_UINT16, TYPE_UINT32,
                                        TYPE_UINT, TYPE_BOOL, TYPE_CHAR, TYPE_REAL32, TYPE_REAL};
static const char *checkedFns[] = {"", "sqrt", "log", "atan2", "abs"};


typedef struct
{
    KernelInfo *kernels;
} OpenCL;


typedef void (CL_API_CALL *ContextCallback)(const char *, const void *, size_t, void *);
typedef void (CL_API_CALL *ProgramCallback)(cl_program, void *);

#define CL_FUNCS(F) \
    F(cl_int,           clGetPlatformIDs,           (cl_uint, cl_platform_id *, cl_uint *)) \
    F(cl_int,           clGetDeviceIDs,             (cl_platform_id, cl_device_type, cl_uint, cl_device_id *, cl_uint *)) \
    F(cl_int,           clGetDeviceInfo,            (cl_device_id, cl_device_info, size_t, void *, size_t *)) \
    F(cl_context,       clCreateContext,            (const cl_context_properties *, cl_uint, const cl_device_id *, ContextCallback, void *, cl_int *)) \
    F(cl_command_queue, clCreateCommandQueue,       (cl_context, cl_device_id, cl_command_queue_properties, cl_int *)) \
    F(cl_program,       clCreateProgramWithSource,  (cl_context, cl_uint, const char **, const size_t *, cl_int *)) \
    F(cl_int,           clBuildProgram,             (cl_program, cl_uint, const cl_device_id *, const char *, ProgramCallback, void *)) \
    F(cl_int,           clGetProgramBuildInfo,      (cl_program, cl_device_id, cl_program_build_info, size_t, void *, size_t *)) \
    F(cl_kernel,        clCreateKernel,             (cl_program, const char *, cl_int *)) \
    F(cl_int,           clGetKernelWorkGroupInfo,   (cl_kernel, cl_device_id, cl_kernel_work_group_info, size_t, void *, size_t *)) \
    F(cl_int,           clSetKernelArg,             (cl_kernel, cl_uint, size_t, const void *)) \
    F(cl_mem,           clCreateBuffer,             (cl_context, cl_mem_flags, size_t, void *, cl_int *)) \
    F(cl_int,           clEnqueueNDRangeKernel,     (cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *, const size_t *, cl_uint, const cl_event *, cl_event *)) \
    F(cl_int,           clEnqueueReadBuffer,        (cl_command_queue, cl_mem, cl_bool, size_t, size_t, void *, cl_uint, const cl_event *, cl_event *)) \
    F(void *,           clEnqueueMapBuffer,         (cl_command_queue, cl_mem, cl_bool, cl_map_flags, size_t, size_t, cl_uint, const cl_event *, cl_event *, cl_int *)) \
    F(cl_int,           clEnqueueUnmapMemObject,    (cl_command_queue, cl_mem, void *, cl_uint, const cl_event *, cl_event *)) \
    F(cl_int,           clFinish,                   (cl_command_queue)) \
    F(cl_int,           clReleaseMemObject,         (cl_mem))

#define CL_FUNC_PTR(type, fn, params) type (CL_API_CALL *fn) params;

// One device for all Umka instances, kept until the process exits
static struct
{
    bool initialized;
    cl_device_id device;
    cl_context context;
    cl_command_queue queue;
    bool fp64;
    char name[256];
    CL_FUNCS(CL_FUNC_PTR)
} cl;


static void *openclSymbol(void *lib, const char *name)
{
#ifdef _WIN32
    return (void *)GetProcAddress(lib, name);
#else
    return dlsym(lib, name);
#endif
}


static bool openclLoadLibrary(void)
{
#ifdef _WIN32
    void *lib = LoadLibraryA("OpenCL.dll");
#elif defined(__APPLE__)
    void *lib = dlopen("/System/Library/Frameworks/OpenCL.framework/OpenCL", RTLD_NOW);
#else
    void *lib = dlopen("libOpenCL.so.1", RTLD_NOW);
    if (!lib)
        lib = dlopen("libOpenCL.so", RTLD_NOW);
#endif

    if (!lib)
        return false;

    #define CL_LOAD(type, fn, params) if (!(*(void **)&cl.fn = openclSymbol(lib, #fn))) return false;
    CL_FUNCS(CL_LOAD)
    return true;
}


// Discrete GPUs first, then integrated GPUs, then other devices
static double openclDeviceScore(cl_device_id device)
{
    cl_device_type type = 0;
    cl_bool unifiedMemory = CL_FALSE;
    cl_uint units = 0, clock = 0;

    cl.clGetDeviceInfo(device, CL_DEVICE_TYPE, sizeof(type), &type, NULL);
    cl.clGetDeviceInfo(device, CL_DEVICE_HOST_UNIFIED_MEMORY, sizeof(unifiedMemory), &unifiedMemory, NULL);
    cl.clGetDeviceInfo(device, CL_DEVICE_MAX_COMPUTE_UNITS, sizeof(units), &units, NULL);
    cl.clGetDeviceInfo(device, CL_DEVICE_MAX_CLOCK_FREQUENCY, sizeof(clock), &clock, NULL);

    const double rank = (type & CL_DEVICE_TYPE_GPU) ? (unifiedMemory ? 1 : 2) : 0;
    return rank * 1e12 + (double)units * clock + 1;
}


static bool openclDeviceInit(void)
{
    if (cl.initialized)
        return cl.queue != NULL;

    cl.initialized = true;

    if (!openclLoadLibrary())
        return false;

    cl_platform_id platforms[16], bestPlatform = NULL;
    cl_uint numPlatforms = 0;
    double bestScore = 0;

    if (cl.clGetPlatformIDs(16, platforms, &numPlatforms) != CL_SUCCESS)
        return false;

    for (cl_uint i = 0; i < numPlatforms && i < 16; i++)
    {
        cl_device_id devices[16];
        cl_uint numDevices = 0;

        if (cl.clGetDeviceIDs(platforms[i], CL_DEVICE_TYPE_ALL, 16, devices, &numDevices) != CL_SUCCESS)
            continue;

        for (cl_uint j = 0; j < numDevices && j < 16; j++)
        {
            const double score = openclDeviceScore(devices[j]);
            if (score > bestScore)
            {
                bestScore = score;
                bestPlatform = platforms[i];
                cl.device = devices[j];
            }
        }
    }

    if (!bestPlatform)
        return false;

    cl_device_fp_config fp64Config = 0;
    cl.clGetDeviceInfo(cl.device, CL_DEVICE_DOUBLE_FP_CONFIG, sizeof(fp64Config), &fp64Config, NULL);
    cl.fp64 = fp64Config != 0;

    cl.clGetDeviceInfo(cl.device, CL_DEVICE_NAME, sizeof(cl.name) - 1, cl.name, NULL);

    const cl_context_properties props[] = {CL_CONTEXT_PLATFORM, (cl_context_properties)bestPlatform, 0};
    cl_int err = CL_SUCCESS;

    cl.context = cl.clCreateContext(props, 1, &cl.device, NULL, NULL, &err);
    if (err != CL_SUCCESS)
        return false;

    cl.queue = cl.clCreateCommandQueue(cl.context, cl.device, 0, &err);
    if (err != CL_SUCCESS)
        cl.queue = NULL;

    return cl.queue != NULL;
}


static void openclBuild(Umka *umka, KernelInfo *info)
{
    const char *sources[] = {preamble, info->source};
    cl_int err = CL_SUCCESS;

    cl_program program = cl.clCreateProgramWithSource(cl.context, 2, sources, NULL, &err);
    if (err == CL_SUCCESS)
        err = cl.clBuildProgram(program, 1, &cl.device, cl.fp64 ? "-D UMKA_FP64" : "", NULL, NULL);

    if (err != CL_SUCCESS)
    {
        char log[8192] = "";
        if (program)
            cl.clGetProgramBuildInfo(program, cl.device, CL_PROGRAM_BUILD_LOG, sizeof(log) - 1, log, NULL);

        fprintf(stderr, "%s\n%s\n", info->source, log);
        umka->error.runtimeHandler(umka, ERR_RUNTIME, "Cannot build kernel at %s (%d)", info->fileName, info->line);
    }

    cl_kernel kernel = cl.clCreateKernel(program, info->name, &err);
    if (err != CL_SUCCESS)
        umka->error.runtimeHandler(umka, ERR_RUNTIME, "Cannot create kernel at %s (%d)", info->fileName, info->line);

    size_t maxLocalSize = 1;
    cl.clGetKernelWorkGroupInfo(kernel, cl.device, CL_KERNEL_WORK_GROUP_SIZE, sizeof(maxLocalSize), &maxLocalSize, NULL);

    info->program = program;
    info->kernel = kernel;
    info->localSize = maxLocalSize < 64 ? maxLocalSize : 64;
}


// Captures of the same dynamic array share a buffer
typedef struct
{
    void *data;
    int64_t len;
    int itemSize;
    bool convert, read, written;
    float *converted;           // 'real' items on devices without FP64
    cl_mem mem;
} Buffer;


static cl_mem openclCreateBuffer(Buffer *buf, cl_int *err)
{
    const cl_mem_flags access = buf->read && buf->written ? CL_MEM_READ_WRITE : buf->written ? CL_MEM_WRITE_ONLY : CL_MEM_READ_ONLY;

    if (buf->len == 0)
        return cl.clCreateBuffer(cl.context, access, 16, NULL, err);

    if (buf->convert)
    {
        buf->converted = malloc(buf->len * sizeof(float));
        if (!buf->converted)
        {
            *err = CL_OUT_OF_HOST_MEMORY;
            return NULL;
        }

        for (int64_t i = 0; i < buf->len; i++)
            buf->converted[i] = (float)((double *)buf->data)[i];

        return cl.clCreateBuffer(cl.context, access | CL_MEM_COPY_HOST_PTR, buf->len * sizeof(float), buf->converted, err);
    }

    return cl.clCreateBuffer(cl.context, access | CL_MEM_USE_HOST_PTR, buf->len * buf->itemSize, buf->data, err);
}


static cl_int openclCopyBack(Buffer *buf)
{
    if (!buf->written || buf->len == 0)
        return CL_SUCCESS;

    if (buf->convert)
    {
        // Items the kernel has not changed keep their precision
        cl_int err = cl.clEnqueueReadBuffer(cl.queue, buf->mem, CL_TRUE, 0, buf->len * sizeof(float), buf->converted, 0, NULL, NULL);
        for (int64_t i = 0; i < buf->len && err == CL_SUCCESS; i++)
            if (buf->converted[i] != (float)((double *)buf->data)[i])
                ((double *)buf->data)[i] = buf->converted[i];
        return err;
    }

    // Buffers created over host memory are synchronized with it by mapping
    cl_int err = CL_SUCCESS;
    void *ptr = cl.clEnqueueMapBuffer(cl.queue, buf->mem, CL_TRUE, CL_MAP_READ, 0, buf->len * buf->itemSize, 0, NULL, NULL, &err);
    if (err == CL_SUCCESS)
        err = cl.clEnqueueUnmapMemObject(cl.queue, buf->mem, ptr, 0, NULL, NULL);
    return err;
}


static KernelInfo *openclFindKernel(Umka *umka, OpenCL *opencl, int64_t entryOffset)
{
    for (KernelInfo *info = opencl->kernels; info; info = info->next)
        if (info->entryOffset == entryOffset)
            return info;

    KernelInfo *info = openclDecompile(umka, entryOffset);
    info->next = opencl->kernels;
    opencl->kernels = info;
    return info;
}


// Untranslatable kernels are errors even if there is no device
static KernelInfo *openclTranslatedKernel(Umka *umka, OpenCL *opencl, const Closure *closure)
{
    KernelInfo *info = openclFindKernel(umka, opencl, closure->entryOffset);
    if (info->error)
        umka->error.runtimeHandler(umka, ERR_RUNTIME, "%s", info->error);
    return info;
}


static void openclReportError(Umka *umka, const KernelInfo *info, const cl_long *errorInfo)
{
    const int line = (int)errorInfo[0];
    const cl_long kind = errorInfo[1], a = errorInfo[2], b = errorInfo[3];

    char msg[DEFAULT_STR_LEN + 1];
    switch (kind)
    {
        case ERROR_INDEX:       snprintf(msg, sizeof(msg), "Index %lld is out of range 0...%lld", (long long)a, (long long)b - 1); break;
        case ERROR_DIV:         snprintf(msg, sizeof(msg), "Division by zero"); break;
        case ERROR_OVERFLOW:    snprintf(msg, sizeof(msg), "Overflow of %s", typeKindSpelling(a > 0 && a < (cl_long)(sizeof(checkedTypes) / sizeof(checkedTypes[0])) ? checkedTypes[a] : TYPE_NONE)); break;
        case ERROR_DOMAIN:      snprintf(msg, sizeof(msg), "%s() domain error", a > 0 && a < (cl_long)(sizeof(checkedFns) / sizeof(checkedFns[0])) ? checkedFns[a] : "?"); break;
        case ERROR_NULL:        snprintf(msg, sizeof(msg), "Dynamic array is null"); break;
        case ERROR_PTR:         snprintf(msg, sizeof(msg), "Pointer is null"); break;
        default:                snprintf(msg, sizeof(msg), "Unknown error %lld", (long long)kind); break;
    }

    umka->error.runtimeHandler(umka, ERR_RUNTIME, "%s in kernel at %s (%d)", msg, info->fileName, line);
}


static bool openclLaunchKernel(Umka *umka, OpenCL *opencl, int64_t n, const Closure *closure)
{
    KernelInfo *info = openclTranslatedKernel(umka, opencl, closure);
    if (!openclDeviceInit())
        return false;

    if (n <= 0)
        return true;

    if (!info->kernel)
        openclBuild(umka, info);

    cl_kernel kernel = info->kernel;
    const char *upvalues = closure->upvalue.data;

    Buffer *bufs = calloc(info->numCaptures + 1, sizeof(Buffer));
    int *bufOfCapture = calloc(info->numCaptures + 1, sizeof(int));
    cl_long *lenOfCapture = calloc(info->numCaptures + 1, sizeof(cl_long));
    int numBufs = 0;

    for (int i = 0; i < info->numCaptures; i++)
    {
        const Capture *capture = &info->captures[i];
        if (!capture->isArray)
            continue;

        // Null arrays are errors only if they are accessed
        const void *field = upvalues + capture->offset;
        const DynArray *array = capture->isPtr ? *(const DynArray **)field : (const DynArray *)field;
        void *data = array ? array->data : NULL;
        const int64_t len = data ? umkaGetDynArrayLen(array) : 0;

        lenOfCapture[i] = !array ? -2 : !data ? -1 : len;

        int j = 0;
        while (j < numBufs && !(data && bufs[j].data == data))
            j++;

        if (j == numBufs)
            bufs[numBufs++] = (Buffer){.data = data, .len = len, .itemSize = capture->itemSize, .convert = capture->itemKind == TYPE_REAL && !cl.fp64};

        bufs[j].read |= capture->read;
        bufs[j].written |= capture->written;
        bufOfCapture[i] = j;
    }

    cl_int err = CL_SUCCESS;
    for (int j = 0; j < numBufs && err == CL_SUCCESS; j++)
        bufs[j].mem = openclCreateBuffer(&bufs[j], &err);

    cl_long errorInfo[4] = {0};
    cl_mem errorMem = NULL;
    if (err == CL_SUCCESS)
        errorMem = cl.clCreateBuffer(cl.context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof(errorInfo), errorInfo, &err);

    // Arguments: work-item count, captured variables (dynamic arrays with their lengths), error information
    int arg = 0;
    const cl_long count = n;
    if (err == CL_SUCCESS)
        err = cl.clSetKernelArg(kernel, arg++, sizeof(count), &count);

    for (int i = 0; i < info->numCaptures && err == CL_SUCCESS; i++)
    {
        const Capture *capture = &info->captures[i];
        const void *field = upvalues + capture->offset;

        if (capture->isArray)
        {
            err = cl.clSetKernelArg(kernel, arg++, sizeof(cl_mem), &bufs[bufOfCapture[i]].mem);
            if (err == CL_SUCCESS)
                err = cl.clSetKernelArg(kernel, arg++, sizeof(cl_long), &lenOfCapture[i]);
        }
        else if (capture->itemKind == TYPE_REAL && !cl.fp64)
        {
            const float converted = (float)*(const double *)field;
            err = cl.clSetKernelArg(kernel, arg++, sizeof(converted), &converted);
        }
        else
            err = cl.clSetKernelArg(kernel, arg++, capture->itemSize, field);
    }

    if (err == CL_SUCCESS)
        err = cl.clSetKernelArg(kernel, arg++, sizeof(cl_mem), &errorMem);

    const size_t localSize = info->localSize;
    const size_t globalSize = (n + localSize - 1) / localSize * localSize;

    if (err == CL_SUCCESS)
        err = cl.clEnqueueNDRangeKernel(cl.queue, kernel, 1, NULL, &globalSize, &localSize, 0, NULL, NULL);

    for (int j = 0; j < numBufs && err == CL_SUCCESS; j++)
        err = openclCopyBack(&bufs[j]);

    if (err == CL_SUCCESS)
        err = cl.clEnqueueReadBuffer(cl.queue, errorMem, CL_TRUE, 0, sizeof(errorInfo), errorInfo, 0, NULL, NULL);

    cl.clFinish(cl.queue);

    for (int j = 0; j < numBufs; j++)
    {
        if (bufs[j].mem)
            cl.clReleaseMemObject(bufs[j].mem);
        free(bufs[j].converted);
    }

    if (errorMem)
        cl.clReleaseMemObject(errorMem);

    free(bufs);
    free(bufOfCapture);
    free(lenOfCapture);

    if (err != CL_SUCCESS)
        umka->error.runtimeHandler(umka, ERR_RUNTIME, "OpenCL error %d in kernel at %s (%d)", err, info->fileName, info->line);

    if (errorInfo[0])
        openclReportError(umka, info, errorInfo);

    return true;
}


static void openclLaunch(UmkaStackSlot *params, UmkaStackSlot *result)
{
    Umka *umka = umkaGetInstance(result);
    OpenCL *opencl = umkaGetUpvalue(params)->data;
    const int64_t n = umkaGetParam(params, 0)->intVal;
    const Closure *closure = (const Closure *)umkaGetParam(params, 1);

    umkaGetResult(params, result)->intVal = openclLaunchKernel(umka, opencl, n, closure);
}


static void openclSource(UmkaStackSlot *params, UmkaStackSlot *result)
{
    Umka *umka = umkaGetInstance(result);
    OpenCL *opencl = umkaGetUpvalue(params)->data;
    const Closure *closure = (const Closure *)umkaGetParam(params, 0);

    umkaGetResult(params, result)->ptrVal = umkaMakeStr(umka, openclTranslatedKernel(umka, opencl, closure)->source);
}


static void openclDevice(UmkaStackSlot *params, UmkaStackSlot *result)
{
    Umka *umka = umkaGetInstance(result);
    umkaGetResult(params, result)->ptrVal = umkaMakeStr(umka, openclDeviceInit() ? cl.name : "");
}


void openclInit(Umka *umka)
{
    OpenCL *opencl = storageAdd(&umka->storage, sizeof(OpenCL));

    compilerAddModule(umka, "gpu.um", gpuModuleSource);
    compilerAddClosure(umka, "openclLaunch", openclLaunch, opencl);
    compilerAddClosure(umka, "openclSource", openclSource, opencl);
    compilerAddClosure(umka, "openclDevice", openclDevice, opencl);
}
