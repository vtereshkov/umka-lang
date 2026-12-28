#ifndef UMKA_OPENCL_H_INCLUDED
#define UMKA_OPENCL_H_INCLUDED

#include "../src/umka_compiler.h"


// Kernel argument made of a captured variable
typedef struct
{
    int offset;
    TypeKind itemKind;          // For dynamic arrays, the item type
    int itemSize;
    bool isArray, isPtr;        // A dynamic array or a pointer to it
    bool read, written;
} Capture;


typedef struct tagKernelInfo
{
    int64_t entryOffset;
    IdentName name;
    const char *fileName;
    int line;
    const char *source;         // Without the preamble
    const char *error;          // Why the kernel cannot be translated
    const Capture *captures;
    int numCaptures;
    void *program, *kernel;     // Built at the first launch
    size_t localSize;
    struct tagKernelInfo *next;
} KernelInfo;


void openclInit(Umka *umka);
KernelInfo *openclDecompile(Umka *umka, int64_t entryOffset);


#endif // UMKA_OPENCL_H_INCLUDED
