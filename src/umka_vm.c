#define __USE_MINGW_ANSI_STDIO 1

//#define UMKA_VM_DEBUG
//#define UMKA_STR_DEBUG

#ifdef UMKA_VM_DEBUG
    #define FORCE_INLINE
    #define UNLIKELY(x)  (x)
#else
    #ifdef _MSC_VER  // MSVC++ only
        #define FORCE_INLINE __forceinline
        #define UNLIKELY(x)  (x)
    #else
        #define FORCE_INLINE __attribute__((always_inline)) inline
        #define UNLIKELY(x)  __builtin_expect(!!(x), 0)
    #endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <math.h>
#include <limits.h>
#include <ctype.h>
#include <inttypes.h>

#include "umka_vm.h"
#include "umka_ident.h"


/*
Virtual machine stack layout (64-bit slots):

    ...                                              <- Address 0
    ...
    ...                                              <- Stack origin
    ...
    Temporary value 1                                <- Stack top
    Temporary value 0
    ...
    Local variable 1
    ...
    Local variable 1
    Local variable 0
    ...
    Local variable 0
    Stack frame layout table pointer
    Reserved
    Caller's stack frame base pointer                <- Stack frame base pointer
    Return address
    Parameter N                                      <- Parameter array passed to external functions
    ...
    Parameter N
    Parameter N - 1
    ...
    Parameter N - 1
    ...                                              <- Stack origin + size
*/


static const char *opcodeSpelling [] =
{
    "NOP",
    "PUSH",
    "PUSH_GLOBAL",
    "PUSH_ZERO",
    "PUSH_LOCAL_PTR",
    "PUSH_LOCAL_PTR_ZERO",
    "PUSH_LOCAL",
    "PUSH_REG",
    "PUSH_UPVALUE",
    "POP",
    "POP_REG",
    "POP_LOCAL",
    "DUP",
    "SWAP",
    "ZERO",
    "DEREF",
    "ASSIGN",
    "SWAP_ASSIGN",
    "ASSIGN_PARAM",
    "UNARY",
    "BINARY",
    "GET_ARRAY_PTR",
    "GET_ARRAY",
    "GET_DYNARRAY_PTR",
    "GET_DYNARRAY",
    "GET_MAP_PTR",
    "GET_MAP",
    "GET_FIELD_PTR",
    "GET_FIELD",
    "ASSERT_TYPE",
    "ASSERT_RANGE",
    "GOTO",
    "GOTO_IF",
    "GOTO_IF_NOT",
    "CALL",
    "CALL_INDIRECT",
    "CALL_EXTERN",
    "CALL_BUILTIN",
    "RETURN",
    "ENTER_FRAME",
    "LEAVE_FRAME",
    "HALT"
};


static const char *builtinSpelling [] =
{
    "printf",
    "fprintf",
    "sprintf",
    "scanf",
    "fscanf",
    "sscanf",
    "makereal",
    "makerealleft",
    "round",
    "trunc",
    "ceil",
    "floor",
    "abs",
    "fabs",
    "sqrt",
    "sin",
    "cos",
    "atan",
    "atan2",
    "exp",
    "log",
    "new",
    "make",
    "makefromarr",
    "makefromstr",
    "makearr",
    "makestr",
    "copy",
    "append",
    "insert",
    "delete",
    "slice",
    "sort",
    "sortfast",
    "len",
    "cap",
    "sizeof",
    "valid",
    "validkey",
    "keys",
    "keysvals",
    "resume",
    "gc",
    "memusage",
    "exit"
};


static const char *regSpelling [] =
{
    "RESULT",
    "SELF",
    "HEAP_COPY",
    "SWITCH_EXPR",
    "EXPR_LIST"
};


// Memory management

static FORCE_INLINE void chunkCallOnFree(HeapPages *pages, HeapChunk *chunk)
{
    UmkaStackSlot layoutBuf[STACK_FRAME_LAYOUT_SIZE_IN_SLOTS(2)];
    StackFrameLayout *layout = (StackFrameLayout *)layoutBuf;

    layout->numParams = 2;
    layout->numParamSlots = 1;
    layout->numResultParams = 0;
    layout->localVarSlots = 0;
    layout->resultType = NULL;
    layout->param[0].firstSlotIndex = 0;     // No upvalues
    layout->param[0].type = NULL;
    layout->param[1].firstSlotIndex = 0;     // Pointer to data to deallocate
    layout->param[1].type = NULL;

    UmkaStackSlot paramsBuf[STACK_FRAME_HEADER_SLOTS + 1] = {0};
    UmkaStackSlot *params = paramsBuf + STACK_FRAME_HEADER_SLOTS;

    *vmGetStackFrameLayout(params) = layout;
    params[0].ptrVal = chunk->data;

    UmkaStackSlot result = {.ptrVal = pages->error->context};     // Upon entry, the result slot stores the Umka instance

    chunk->onFree(params, &result);
}


static FORCE_INLINE void flexArrayInit(AnyFlexArray *array, int64_t itemSize, Storage *storage)
{
    array->len = 0;
    array->capacity = 16;
    array->itemSize = itemSize;
    array->storage = storage;
    array->data = storageAdd(storage, array->capacity * itemSize);
}


static FORCE_INLINE void *flexArrayGet(const AnyFlexArray *array, int64_t index)
{
    return (char *)array->data + index * array->itemSize;
}


static FORCE_INLINE void *flexArrayPush(AnyFlexArray *array)
{
    if (UNLIKELY(array->len == array->capacity))
    {
        array->capacity *= 2;
        array->data = storageRealloc(array->storage, array->data, array->capacity * array->itemSize);
    }
    return flexArrayGet(array, array->len++);
}


static FORCE_INLINE void *flexArrayPop(AnyFlexArray *array)
{
    return flexArrayGet(array, --array->len);
}


static FORCE_INLINE void *flexArrayInsert(AnyFlexArray *array, int64_t index)
{
    flexArrayPush(array);
    char *item = flexArrayGet(array, index);
    memmove(item + array->itemSize, item, (array->len - 1 - index) * array->itemSize);
    return item;
}


static FORCE_INLINE void flexArrayDelete(AnyFlexArray *array, int64_t index)
{
    char *item = flexArrayGet(array, index);
    memmove(item, item + array->itemSize, (array->len - 1 - index) * array->itemSize);
    array->len--;
}


static FORCE_INLINE void gcCandidatePush(GCCandidates *candidates, void *ptr, const Type *type)
{
    *(GCCandidate *)flexArrayPush((AnyFlexArray *)candidates) = (GCCandidate){.ptr = ptr, .type = type};
}


static FORCE_INLINE void gcCandidatePushDeref(GCCandidates *candidates, void *ptr, const Type *type)
{
    if (type->isGarbageCollected)
    {
        void *data = ptr;
        if (type->kind == TYPE_PTR || type->kind == TYPE_STR || type->kind == TYPE_FIBER)
            data = *(void **)data;

        gcCandidatePush(candidates, data, type);
    }
}


static FORCE_INLINE void gcCandidatePushArrayItems(GCCandidates *candidates, void *ptr, const Type *type, int64_t len)
{
    char *itemPtr = ptr;
    for (int64_t i = 0; i < len; i++)
    {
        gcCandidatePushDeref(candidates, itemPtr, type->base);
        itemPtr += type->base->size;
    }
}


static FORCE_INLINE void gcCandidatePushStructFields(GCCandidates *candidates, void *ptr, const Type *type)
{
    for (int i = 0; i < type->numItems; i++)
        gcCandidatePushDeref(candidates, (char *)ptr + type->field[i]->offset, type->field[i]->type);
}


static FORCE_INLINE void gcCandidatePop(GCCandidates *candidates, void **ptr, const Type **type)
{
    const GCCandidate *candidate = flexArrayPop((AnyFlexArray *)candidates);
    *ptr = candidate->ptr;
    *type = candidate->type;
}


static FORCE_INLINE const StackFrameLayout *stackGetFrameLayout(const Slot *base)
{
    return base[-2].ptrVal;
}


static FORCE_INLINE int stackGetFrameReturnOffset(const Slot *base)
{
    return base[1].intVal;
}


static FORCE_INLINE Slot *stackGetFrameParams(const Slot *base)
{
    return (Slot *)&base[2];
}


static FORCE_INLINE bool stackUnwind(Fiber *fiber, const Slot **base, int *ip)
{
    if (*base == fiber->stack + fiber->stackSize - 1)
        return false;

    const int returnOffset = stackGetFrameReturnOffset(*base);
    if (returnOffset == RETURN_FROM_FIBER || returnOffset == RETURN_FROM_VM)
        return false;

    *base = (*base)->ptrVal;
    if (ip)
        *ip = returnOffset;
    return true;
}


static void pageInit(HeapPages *pages, Storage *storage, Error *error)
{
    pages->first = pages->firstRecycled = pages->lastAccessed = NULL;
    pages->lowest = pages->highest = NULL;
    pages->occupiedSize = 0;
    pages->occupiedSizeThreshold = MEM_MIN_GC_THRESHOLD;
    pages->gcRequested = false;
    flexArrayInit((AnyFlexArray *)&pages->sorted,     sizeof(HeapPage *),  storage);
    flexArrayInit((AnyFlexArray *)&pages->reachables, sizeof(GCCandidate), storage);
    flexArrayInit((AnyFlexArray *)&pages->roots,      sizeof(GCCandidate), storage);
    flexArrayInit((AnyFlexArray *)&pages->hostRoots,  sizeof(GCCandidate), storage);
    pages->error = error;
}


static FORCE_INLINE HeapChunk *pageGetChunk(const HeapPage *page, void *ptr)
{
    const int chunkOffset = ((char *)ptr - (char *)page->data) % page->chunkSize;
    return (HeapChunk *)((char *)ptr - chunkOffset);
}


static FORCE_INLINE HeapChunk *chunkGetHeader(void *data)
{
    return (HeapChunk *)((char *)data - sizeof(HeapChunk));
}


static FORCE_INLINE void chunkFree(HeapPages *pages, HeapPage *page, HeapChunk *chunk)
{
    if (chunk->onFree)
        chunkCallOnFree(pages, chunk);

    chunk->allocated = false;
    chunk->nextFree = page->firstFree;
    page->firstFree = chunk;

    page->numAllocatedChunks--;
    pages->occupiedSize -= chunk->size;
}


static void pageFree(HeapPages *pages)
{
    for (HeapPage *page = pages->first; page;)
    {
        HeapPage *next = page->next;

        // Call custom deallocators, if any
        for (int i = 0; i < page->numOccupiedChunks; i++)
        {
            HeapChunk *chunk = (HeapChunk *)((char *)page->data + i * page->chunkSize);
            if (chunk->allocated && chunk->onFree)
                chunkCallOnFree(pages, chunk);
        }

        free(page);
        page = next;
    }

    // Remove remaining recycled pages
    for (HeapPage *page = pages->firstRecycled; page;)
    {
        HeapPage *next = page->next;
        free(page);
        page = next;
    }
}


static FORCE_INLINE void pageMoveToRecycled(HeapPages *pages, HeapPage *page)
{
    page->next = pages->firstRecycled;
    pages->firstRecycled = page;
}


static FORCE_INLINE HeapPage *pageFindRecycled(HeapPages *pages, int size)
{
    while (pages->firstRecycled)
    {
        HeapPage *page = pages->firstRecycled;
        pages->firstRecycled = pages->firstRecycled->next;

        const int recycledSize = page->numChunks * page->chunkSize;
        if (recycledSize >= size)
            return page;

        free(page);
    }

    return NULL;
}


static FORCE_INLINE int pageFindSortedIndex(const HeapPages *pages, const void *ptr)
{
    HeapPage *const *sorted = pages->sorted.data;

    int low = 0;
    int high = pages->sorted.len;
    
    while (low < high)
    {
        const int mid = (low + high) / 2;
        if ((const void *)sorted[mid]->data <= ptr)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}


static HeapPage *pageAdd(HeapPages *pages, int numChunks, int chunkSize)
{
    const int size = numChunks * chunkSize;

    // Try finding a recycled page
    HeapPage *page = pageFindRecycled(pages, size);
    if (!page)
    {
        page = malloc(sizeof(HeapPage) + size);
        if (UNLIKELY(!page))
            pages->error->runtimeHandler(pages->error->context, ERR_RUNTIME, "Out of memory");
    }

    page->numChunks = numChunks;
    page->numOccupiedChunks = 0;
    page->numAllocatedChunks = 0;
    page->chunkSize = chunkSize;
    page->prev = NULL;
    page->next = pages->first;
    page->firstFree = NULL;
    page->end = (char *)page->data + size;

    if (pages->first)
        pages->first->prev = page;
    pages->first = page;

    const int index = pageFindSortedIndex(pages, page->data);
    *(HeapPage **)flexArrayInsert((AnyFlexArray *)&pages->sorted, index) = page;

    if (!pages->lowest || pages->lowest > (char *)page->data)
        pages->lowest = (char *)page->data;

    if (!pages->highest || pages->highest < page->end)
        pages->highest = page->end;

    pages->lastAccessed = page;

    return page;
}


static void pageRemove(HeapPages *pages, HeapPage *page)
{
    if (page == pages->first)
        pages->first = page->next;

    if (page->prev)
        page->prev->next = page->next;

    if (page->next)
        page->next->prev = page->prev;

    if (page == pages->lastAccessed)
        pages->lastAccessed = pages->first;

    const int index = pageFindSortedIndex(pages, page->data) - 1;
    flexArrayDelete((AnyFlexArray *)&pages->sorted, index);

    pageMoveToRecycled(pages, page);
}


static FORCE_INLINE bool pageContainsPtr(const HeapPage *page, void *ptr)
{
    return ptr >= (void *)page->data && ptr < (void *)page->end;
}


static FORCE_INLINE HeapPage *pageFind(HeapPages *pages, void *ptr)
{
    if (ptr < (void *)pages->lowest || ptr >= (void *)pages->highest)
        return NULL;

    if (pages->lastAccessed && pageContainsPtr(pages->lastAccessed, ptr))
        return pages->lastAccessed;

    HeapPage *const *sorted = pages->sorted.data;
    const int index = pageFindSortedIndex(pages, ptr) - 1;
    if (index >= 0 && pageContainsPtr(sorted[index], ptr))
    {
        pages->lastAccessed = sorted[index];
        return sorted[index];
    }

    return NULL;
}


static FORCE_INLINE HeapPage *pageFindForAlloc(HeapPages *pages, int chunkSize)
{
    HeapPage *bestPage = NULL;
    int bestSize = INT_MAX;

    for (HeapPage *page = pages->first; page; page = page->next)
    {
        if (page->firstFree || page->numOccupiedChunks < page->numChunks)
        {
            if (page->chunkSize == chunkSize)
            {
                pages->lastAccessed = page;
                return page;
            }

            if (page->chunkSize > chunkSize && page->chunkSize < bestSize)
            {
                bestPage = page;
                bestSize = page->chunkSize;
            }
        }
    }

    if (bestPage)
        pages->lastAccessed = bestPage;
    return bestPage;
}


static FORCE_INLINE void *chunkAlloc(HeapPages *pages, int64_t size, const Type *type, UmkaExternFunc onFree, Error *error)
{
    // Page layout: header, data, footer (char), padding, header, data, footer (char), padding...
    const int64_t chunkSize = align(sizeof(HeapChunk) + align(size + 1, sizeof(int64_t)), MEM_MIN_HEAP_CHUNK);

    if (UNLIKELY(size < 0 || chunkSize > INT_MAX))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Cannot allocate a block of %lld bytes", size);

    HeapPage *page = pageFindForAlloc(pages, chunkSize);
    if (!page)
    {
        int numChunks = MEM_MIN_HEAP_PAGE / chunkSize;
        if (numChunks == 0)
            numChunks = 1;

        page = pageAdd(pages, numChunks, chunkSize);
    }

    HeapChunk *chunk = page->firstFree;
    if (chunk)
        page->firstFree = chunk->nextFree;
    else
        chunk = (HeapChunk *)((char *)page->data + page->numOccupiedChunks++ * page->chunkSize);

    memset(chunk, 0, page->chunkSize);
    chunk->size = size;
    chunk->type = type;
    chunk->onFree = onFree;
    chunk->allocated = true;

    page->numAllocatedChunks++;
    pages->occupiedSize += size;

    if (UNLIKELY(pages->occupiedSize > pages->occupiedSizeThreshold))
        pages->gcRequested = true;

    return chunk->data;
}


// Helper functions

static FORCE_INLINE int fsgetc(FILE *file, char *string, int *len)
{
    const int ch = string ? string[*len] : file ? fgetc(file) : EOF;
    (*len)++;
    return ch;
}


static int fsnprintf(FILE *file, char *string, int size, const char *format, ...)
{
    va_list args;
    va_start(args, format);

    const int res = file ? vfprintf(file, format, args) : vsnprintf(string, size, format, args);

    va_end(args);
    return res;
}


static int fsscanf(FILE *file, char *string, const char *format, ...)
{
    va_list args;
    va_start(args, format);

    int res = string ? vsscanf(string, format, args) : vfscanf(file, format, args);

    va_end(args);
    return res;
}


static FORCE_INLINE char *fsscanfString(Storage *storage, FILE *file, char *string, int *len)
{
    int capacity = 8;
    char *str = storageAdd(storage, capacity);

    *len = 0;
    int writtenLen = 0;
    int ch = ' ';

    // Skip whitespace
    while (isspace(ch))
        ch = fsgetc(file, string, len);

    // Read string
    while (ch && ch != EOF && !isspace(ch))
    {
        str[writtenLen++] = ch;
        if (writtenLen == capacity - 1)
        {
            capacity *= 2;
            str = storageRealloc(storage, str, capacity);
        }
        ch = fsgetc(file, string, len);
    }

    str[writtenLen] = '\0';
    return str;
}


typedef int (*QSortCompareFn)(const void *a, const void *b, void *context);


FORCE_INLINE void qsortSwap(void *a, void *b, void *temp, int itemSize)
{
    memcpy(temp, a, itemSize);
    memcpy(a, b, itemSize);
    memcpy(b, temp, itemSize);
}


FORCE_INLINE char *qsortPartition(char *first, char *last, int itemSize, QSortCompareFn compare, void *context, void *temp)
{
    char *middle = first + (last - first) / itemSize / 2 * itemSize;
    qsortSwap(first, middle, temp, itemSize);

    char *pivot = first;

    char *i = first + itemSize;
    char *j = last;

    while (true)
    {
        while (i < last && compare(i, pivot, context) < 0)
            i += itemSize;

        while (j > first && compare(j, pivot, context) > 0)
            j -= itemSize;

        if (i >= j)
            break;

        qsortSwap(i, j, temp, itemSize);

        i += itemSize;
        j -= itemSize;
    }

    qsortSwap(pivot, j, temp, itemSize);

    return j;
}


static void qsortEx(char *first, char *last, int itemSize, QSortCompareFn compare, void *context, void *temp)
{
    while (first < last)
    {
        char *partition = qsortPartition(first, last, itemSize, compare, context, temp);

        if (partition - first < last - partition)
        {
            qsortEx(first, partition - itemSize, itemSize, compare, context, temp);
            first = partition + itemSize;
        }
        else
        {
            qsortEx(partition + itemSize, last, itemSize, compare, context, temp);
            last = partition - itemSize;
        }
    }
}


// Virtual machine

static void gcResetRoots(HeapPages *pages, const Idents *idents);


void vmInit(VM *vm, Storage *storage, int stackSize, bool fileSystemEnabled, Error *error)
{
    vm->storage = storage;
    vm->fiber = vm->mainFiber = storageAdd(vm->storage, sizeof(Fiber));
    vm->fiber->parent = NULL;
    vm->fiber->vm = vm;
    vm->fiber->alive = true;
    vm->fiber->fileSystemEnabled = fileSystemEnabled;

    pageInit(&vm->pages, vm->storage, error);

    vm->fiber->stack = chunkAlloc(&vm->pages, stackSize * sizeof(Slot), NULL, NULL, error);
    vm->fiber->stackSize = stackSize;

    memset(&vm->hooks, 0, sizeof(vm->hooks));
    vm->callNesting = 0;
    vm->error = error;

    srand(1);
}


void vmFree(VM *vm)
{
    pageFree(&vm->pages);
}


void vmReset(VM *vm, const Instruction *code, const DebugInfo *debugPerInstr, const Idents *idents)
{
    gcResetRoots(&vm->pages, idents);

    vm->fiber = vm->mainFiber;
    vm->fiber->code = code;
    vm->fiber->debugPerInstr = debugPerInstr;
    vm->fiber->ip = 0;
    vm->fiber->top = vm->fiber->base = vm->fiber->stack + vm->fiber->stackSize - 1;
}


static void vmLoop(VM *vm);


static FORCE_INLINE void doCheckStr(const char *str, Error *error)
{
#ifdef UMKA_STR_DEBUG
    if (!str)
        return;

    const StrDimensions *dims = getStrDims(str);
    if (UNLIKELY(dims->len != strlen(str) || dims->capacity < dims->len + 1))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Invalid string: %s", str);
#endif
}


static FORCE_INLINE char *doGetEmptyStr(void);
static FORCE_INLINE void doGetEmptyDynArray(DynArray *array, const Type *type);


static FORCE_INLINE void doHook(Fiber *fiber, const UmkaHookFunc *hooks, UmkaHookEvent event)
{
    if (!hooks || !hooks[event])
        return;

    const DebugInfo *debug = &fiber->debugPerInstr[fiber->ip];
    hooks[event](debug->fileName, debug->fnName, fiber->id);
}


static FORCE_INLINE void doSwapImpl(Slot *slot)
{
    Slot val = slot[0];
    slot[0] = slot[1];
    slot[1] = val;
}


static FORCE_INLINE void doDerefImpl(Slot *slot, TypeKind typeKind, Error *error)
{
    if (UNLIKELY(!slot->ptrVal))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Pointer is null");

    switch (typeKind)
    {
        case TYPE_INT8:         slot->intVal     = *(int8_t         *)slot->ptrVal; break;
        case TYPE_INT16:        slot->intVal     = *(int16_t        *)slot->ptrVal; break;
        case TYPE_INT32:        slot->intVal     = *(int32_t        *)slot->ptrVal; break;
        case TYPE_INT:          slot->intVal     = *(int64_t        *)slot->ptrVal; break;
        case TYPE_UINT8:        slot->intVal     = *(uint8_t        *)slot->ptrVal; break;
        case TYPE_UINT16:       slot->intVal     = *(uint16_t       *)slot->ptrVal; break;
        case TYPE_UINT32:       slot->intVal     = *(uint32_t       *)slot->ptrVal; break;
        case TYPE_UINT:         slot->uintVal    = *(uint64_t       *)slot->ptrVal; break;
        case TYPE_BOOL:         slot->intVal     = *(bool           *)slot->ptrVal; break;
        case TYPE_CHAR:         slot->intVal     = *(unsigned char  *)slot->ptrVal; break;
        case TYPE_REAL32:       slot->realVal    = *(float          *)slot->ptrVal; break;
        case TYPE_REAL:         slot->realVal    = *(double         *)slot->ptrVal; break;
        case TYPE_PTR:          slot->ptrVal     = *(void *         *)slot->ptrVal; break;
        case TYPE_STR:
        {
            slot->ptrVal = *(void **)slot->ptrVal;
            doCheckStr((char *)slot->ptrVal, error);
            break;
        }
        case TYPE_ARRAY:
        case TYPE_DYNARRAY:
        case TYPE_MAP:
        case TYPE_STRUCT:
        case TYPE_INTERFACE:
        case TYPE_CLOSURE:      break;  // Always represented by pointer, not dereferenced
        case TYPE_FIBER:        slot->ptrVal     = *(void *         *)slot->ptrVal; break;
        case TYPE_FN:           slot->intVal     = *(int64_t        *)slot->ptrVal; break;

        default:                error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;
    }
}


static FORCE_INLINE void doAssignImpl(void *lhs, Slot rhs, TypeKind typeKind, int structSize, Error *error)
{
    if (UNLIKELY(!lhs))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Pointer is null");

    Const rhsConstant = {.intVal = rhs.intVal};
    if (UNLIKELY(typeOverflow(typeKind, rhsConstant)))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Overflow of %s", typeKindSpelling(typeKind));

    switch (typeKind)
    {
        case TYPE_INT8:         *(int8_t        *)lhs = rhs.intVal;  break;
        case TYPE_INT16:        *(int16_t       *)lhs = rhs.intVal;  break;
        case TYPE_INT32:        *(int32_t       *)lhs = rhs.intVal;  break;
        case TYPE_INT:          *(int64_t       *)lhs = rhs.intVal;  break;
        case TYPE_UINT8:        *(uint8_t       *)lhs = rhs.intVal;  break;
        case TYPE_UINT16:       *(uint16_t      *)lhs = rhs.intVal;  break;
        case TYPE_UINT32:       *(uint32_t      *)lhs = rhs.intVal;  break;
        case TYPE_UINT:         *(uint64_t      *)lhs = rhs.uintVal; break;
        case TYPE_BOOL:         *(bool          *)lhs = rhs.intVal;  break;
        case TYPE_CHAR:         *(unsigned char *)lhs = rhs.intVal;  break;
        case TYPE_REAL32:       *(float         *)lhs = rhs.realVal; break;
        case TYPE_REAL:         *(double        *)lhs = rhs.realVal; break;
        case TYPE_PTR:          *(void *        *)lhs = rhs.ptrVal;  break;
        case TYPE_STR:
        {
            doCheckStr((char *)rhs.ptrVal, error);
            *(void **)lhs = rhs.ptrVal;
            break;
        }
        case TYPE_ARRAY:
        case TYPE_DYNARRAY:
        case TYPE_MAP:
        case TYPE_STRUCT:
        case TYPE_INTERFACE:
        case TYPE_CLOSURE:
        {
            if (UNLIKELY(!rhs.ptrVal))
                error->runtimeHandler(error->context, ERR_RUNTIME, "Pointer is null");
            memcpy(lhs, rhs.ptrVal, structSize);
            break;
        }
        case TYPE_FIBER:        *(void *        *)lhs = rhs.ptrVal;  break;
        case TYPE_FN:           *(int64_t       *)lhs = rhs.intVal;  break;

        default:                error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;
    }
}


// A pointer to a local can only be stored into its own stack frame or a younger one, never into an older frame, another fiber's stack, the heap or a global
static FORCE_INLINE void doCheckPtrEscape(Fiber *fiber, void *loc, Error *error)
{
    void *ptr = *(void **)loc;

    if (ptr < (void *)fiber->top || ptr >= (void *)(fiber->stack + fiber->stackSize))
        return;

    for (Slot *base = fiber->base; base != fiber->stack + fiber->stackSize - 1; base = base->ptrVal)
    {
        const Slot *frameEnd = stackGetFrameParams(base) + stackGetFrameLayout(base)->numParamSlots;
        if (ptr >= (void *)frameEnd)
            continue;

        if (UNLIKELY(loc < (void *)fiber->top || loc >= (void *)frameEnd))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Pointer to a local variable escapes from the function");
        break;
    }
}


// Only pointers, interfaces and dynamic arrays (variadic parameter lists are stored on the stack) may point to locals, so the rest of the value is skipped
static void doCheckEscapes(Fiber *fiber, void *dest, const Type *type, Error *error)
{
    if (!type->mayPointToStack)
        return;

    switch (type->kind)
    {
        case TYPE_PTR:
        {
            doCheckPtrEscape(fiber, dest, error);
            break;
        }

        case TYPE_INTERFACE:
        {
            doCheckPtrEscape(fiber, &((Interface *)dest)->self, error);
            break;
        }

        case TYPE_DYNARRAY:
        {
            doCheckPtrEscape(fiber, &((DynArray *)dest)->data, error);
            break;
        }

        case TYPE_ARRAY:
        {
            for (int i = 0; i < type->numItems; i++)
                doCheckEscapes(fiber, (char *)dest + i * type->base->size, type->base, error);
            break;
        }

        case TYPE_STRUCT:
        case TYPE_CLOSURE:
        {
            for (int i = 0; i < type->numItems; i++)
                doCheckEscapes(fiber, (char *)dest + type->field[i]->offset, type->field[i]->type, error);
            break;
        }

        default:
            break;
    }
}


// Items copied to the heap from a variadic parameter list on the stack may point to locals
static void doCheckCopiedItemEscapes(Fiber *fiber, const void *srcItems, void *destItems, const Type *itemType, int64_t len, Error *error)
{
    if (!itemType->mayPointToStack || srcItems < (void *)fiber->top || srcItems >= (void *)(fiber->stack + fiber->stackSize))
        return;

    for (int64_t i = 0; i < len; i++)
        doCheckEscapes(fiber, (char *)destItems + i * itemType->size, itemType, error);
}


static int64_t doCompare(Slot lhs, Slot rhs, const Type *type, Error *error)
{
    switch (type->kind)
    {
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:   return lhs.intVal - rhs.intVal;
        case TYPE_UINT:     return (lhs.uintVal == rhs.uintVal) ? 0 : (lhs.uintVal > rhs.uintVal) ? 1 : -1;
        case TYPE_BOOL:
        case TYPE_CHAR:     return lhs.intVal - rhs.intVal;
        case TYPE_REAL32:
        case TYPE_REAL:
        {
            const double diff = lhs.realVal - rhs.realVal;
            return (diff == 0.0) ? 0 : (diff > 0.0) ? 1 : -1;
        }
        case TYPE_PTR:      return (char *)lhs.ptrVal - (char *)rhs.ptrVal;
        case TYPE_STR:
        {
            const char *lhsStr = lhs.ptrVal;
            if (!lhsStr)
                lhsStr = doGetEmptyStr();

            const char *rhsStr = rhs.ptrVal;
            if (!rhsStr)
                rhsStr = doGetEmptyStr();

            doCheckStr(lhsStr, error);
            doCheckStr(rhsStr, error);

            return strcmp(lhsStr, rhsStr);
        }
        case TYPE_ARRAY:
        case TYPE_STRUCT:
        {
            for (int i = 0; i < type->numItems; i++)
            {
                const Type *itemType = (type->kind == TYPE_ARRAY) ? type->base : type->field[i]->type;
                const int itemOffset = (type->kind == TYPE_ARRAY) ? (i * itemType->size) : type->field[i]->offset;                
                
                Slot lhsItem = {.ptrVal = (char *)lhs.ptrVal + itemOffset};
                Slot rhsItem = {.ptrVal = (char *)rhs.ptrVal + itemOffset};
            
                doDerefImpl(&lhsItem, itemType->kind, error);
                doDerefImpl(&rhsItem, itemType->kind, error);

                const int64_t itemDiff = doCompare(lhsItem, rhsItem, itemType, error);
                if (itemDiff != 0)
                    return itemDiff;
            }
            return 0;
        }
        case TYPE_DYNARRAY:
        {
            const DynArray *lhsArray = lhs.ptrVal;
            if (UNLIKELY(!lhsArray))
                error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

            const int64_t lhsLen = lhsArray->data ? getDims(lhsArray)->len : 0;

            const DynArray *rhsArray = rhs.ptrVal;
            if (UNLIKELY(!rhsArray))
                error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

            const int64_t rhsLen = rhsArray->data ? getDims(rhsArray)->len : 0;

            for (int i = 0; ; i++)
            {
                if (i == lhsLen && i == rhsLen)
                    return 0;
                if (i == lhsLen)
                    return -1;
                if (i == rhsLen)
                    return 1;
                
                const int itemOffset = i * type->base->size;                
                
                Slot lhsItem = {.ptrVal = (char *)lhsArray->data + itemOffset};
                Slot rhsItem = {.ptrVal = (char *)rhsArray->data + itemOffset};
            
                doDerefImpl(&lhsItem, type->base->kind, error);
                doDerefImpl(&rhsItem, type->base->kind, error);

                const int64_t itemDiff = doCompare(lhsItem, rhsItem, type->base, error);
                if (itemDiff != 0)
                    return itemDiff;
            }
            return 0;
        }
                
        default: error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return 0;
    }
}


static void gcResetRoots(HeapPages *pages, const Idents *idents)
{
    pages->roots.len = 0;

    for (const Ident *ident = idents->first; ident; ident = ident->next)
        if (ident->isGloballyAllocated && ident->type->isGarbageCollected)
            gcCandidatePush(&pages->roots, ident->ptr, ident->type);
}


static FORCE_INLINE HeapChunk *gcFindUnmarkedChunk(HeapPages *pages, void *ptr)
{
    HeapPage *page = pageFind(pages, ptr);
    if (!page)
        return NULL;

    HeapChunk *chunk = pageGetChunk(page, ptr);
    if (!chunk->allocated || chunk->reachable)
        return NULL;

    return chunk;
}


static FORCE_INLINE void gcMarkPtr(HeapPages *pages, void *ptr, const Type *ptrType)
{
    HeapChunk *chunk = gcFindUnmarkedChunk(pages, ptr);
    if (!chunk)
        return;

    switch (chunk->kind)
    {
        case CHUNK_DATA:
        {
            chunk->reachable = true;

            if (chunk->type)
                gcCandidatePushDeref(&pages->reachables, chunk->data, chunk->type);
            else if (ptrType)
                gcCandidatePushDeref(&pages->reachables, ptr, ptrType->base);
            break;
        }

        case CHUNK_DYNARRAY_DATA:
        {
            chunk->reachable = true;

            const DynArrayDimensions *dims = (DynArrayDimensions *)chunk->data;
            gcCandidatePushArrayItems(&pages->reachables, (char *)chunk->data + sizeof(DynArrayDimensions), chunk->type, dims->len);
            break;
        }

        case CHUNK_FIBER_DATA:
        {
            // Marked and scanned when the candidate is popped, just as if the fiber were reached through a fiber variable
            gcCandidatePush(&pages->reachables, chunk->data, chunk->type);
            break;
        }
    }
}


static void gcMarkFiberData(HeapPages *pages, const Fiber *fiber)
{
    // The parent fiber is not referenced from the stack, but resume() needs it
    gcMarkPtr(pages, fiber->parent, NULL);
    gcMarkPtr(pages, fiber->stack, NULL);

    for (int i = 0; i < NUM_REGS; i++)
        gcMarkPtr(pages, fiber->reg[i].ptrVal, NULL);

    // The stack carries no type info, so it is scanned conservatively (any word can be a pointer)
    for (void **loc = (void **)fiber->top; loc < (void **)(fiber->stack + fiber->stackSize); loc++)
        gcMarkPtr(pages, *loc, NULL);
}


static void gcMark(Fiber *fiber, HeapPages *pages)
{
    pages->reachables.len = 0;

    // Roots: all the fibers being executed
    for (const Fiber *parentFiber = fiber; parentFiber; parentFiber = parentFiber->parent)
    {
        // A running fiber may be referenced from nowhere else, so its own chunk (if any - the main fiber is not on the heap) must be kept alive
        HeapPage *page = pageFind(pages, (void *)parentFiber);
        if (page)
        {
            HeapChunk *chunk = pageGetChunk(page, (void *)parentFiber);
            chunk->reachable = true;
        }
        gcMarkFiberData(pages, parentFiber);
    }

    // Roots: global variables
    const GCCandidate *roots = pages->roots.data;
    for (int i = 0; i < pages->roots.len; i++)
        gcCandidatePushDeref(&pages->reachables, roots[i].ptr, roots[i].type);

    // Roots: chunks referenced by the host
    const GCCandidate *hostRoots = pages->hostRoots.data;
    for (int i = 0; i < pages->hostRoots.len; i++)
        gcMarkPtr(pages, hostRoots[i].ptr, hostRoots[i].type);

    while (pages->reachables.len > 0)
    {
        void *ptr = NULL;
        const Type *type = NULL;
        gcCandidatePop(&pages->reachables, &ptr, &type);

        switch (type->kind)
        {
            case TYPE_PTR:
            {
                gcMarkPtr(pages, ptr, type);
                break;
            }

            case TYPE_STR:
            {
                gcMarkPtr(pages, ptr, NULL);
                break;
            }

            case TYPE_FIBER:
            {
                // A fiber is scanned once, when its chunk gets marked. The main fiber is not on the heap and is scanned as a root
                HeapChunk *chunk = gcFindUnmarkedChunk(pages, ptr);
                if (chunk)
                {
                    chunk->reachable = true;
                    const Fiber *fiber = (const Fiber *)chunk->data;
                    gcMarkFiberData(pages, fiber);
                }
                break;
            }

            case TYPE_ARRAY:
            {
                gcCandidatePushArrayItems(&pages->reachables, ptr, type, type->numItems);
                break;
            }

            case TYPE_STRUCT:
            case TYPE_CLOSURE:
            {
                gcCandidatePushStructFields(&pages->reachables, ptr, type);
                break;
            }

            case TYPE_DYNARRAY:
            {
                const DynArray *array = (const DynArray *)ptr;
                gcMarkPtr(pages, array->data, NULL);
                break;
            }

            case TYPE_MAP:
            {
                const Map *map = (const Map *)ptr;
                gcCandidatePush(&pages->reachables, map->root, typeMapNodePtr(type));
                break;
            }

            case TYPE_INTERFACE:
            {
                const Interface *interface = (const Interface *)ptr;
                if (interface->self && interface->selfType)
                    gcCandidatePush(&pages->reachables, interface->self, interface->selfType);
                break;
            }

            default: 
                break;
        }
    }
}


static void gcSweep(HeapPages *pages)
{
    for (HeapPage *page = pages->first; page;)
    {
        HeapPage *next = page->next;

        for (int i = 0; i < page->numOccupiedChunks; i++)
        {
            HeapChunk *chunk = (HeapChunk *)((char *)page->data + i * page->chunkSize);
            if (!chunk->allocated)
                continue;

            if (chunk->reachable)
                chunk->reachable = false;
            else
                chunkFree(pages, page, chunk);
        }

        if (page->numAllocatedChunks == 0)
            pageRemove(pages, page);

        page = next;
    }
}


static void vmCollectGarbage(VM *vm)
{
    HeapPages *pages = &vm->pages;

    gcMark(vm->fiber, &vm->pages);
    gcSweep(pages);

    pages->occupiedSizeThreshold = 2 * pages->occupiedSize;
    if (pages->occupiedSizeThreshold < MEM_MIN_GC_THRESHOLD)
        pages->occupiedSizeThreshold = MEM_MIN_GC_THRESHOLD;

    pages->gcRequested = false;
}


static FORCE_INLINE char *doAllocStr(HeapPages *pages, int64_t len, Error *error)
{
    StrDimensions dims = {.len = len, .capacity = 2 * (len + 1)};

    if (dims.capacity > INT_MAX - MEM_MIN_FREE_HEAP)
        dims.capacity = INT_MAX - MEM_MIN_FREE_HEAP;
    if (dims.capacity < dims.len)
        dims.capacity = dims.len;

    char *dimsAndData = chunkAlloc(pages, sizeof(StrDimensions) + dims.capacity, NULL, NULL, error);
    *(StrDimensions *)dimsAndData = dims;

    char *data = dimsAndData + sizeof(StrDimensions);
    data[len] = 0;

    return data;
}


static FORCE_INLINE char *doGetEmptyStr(void)
{
    typedef struct
    {
        StrDimensions dims;
        char data[1];
    } EmptyStr;

    static EmptyStr emptyStr = {.dims = {.len = 0, .capacity = 1}, .data = ""};
    return emptyStr.data;
}


static FORCE_INLINE void doAllocDynArray(HeapPages *pages, DynArray *array, const Type *type, int64_t len, bool canGrow, Error *error)
{
    array->type     = type;
    array->itemSize = array->type->base->size;

    if (UNLIKELY(len < 0 || len > INT_MAX))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal array length");    

    DynArrayDimensions dims = {.len = len, .capacity = canGrow ? 2 * (len + 1) : len};

    if (dims.capacity * array->itemSize > INT_MAX - MEM_MIN_FREE_HEAP)
        dims.capacity = (INT_MAX - MEM_MIN_FREE_HEAP) / array->itemSize;
    if (dims.capacity < dims.len)
        dims.capacity = dims.len;

    char *dimsAndData = chunkAlloc(pages, sizeof(DynArrayDimensions) + dims.capacity * array->itemSize, array->type, NULL, error);
    chunkGetHeader(dimsAndData)->kind = CHUNK_DYNARRAY_DATA;
    *(DynArrayDimensions *)dimsAndData = dims;

    array->data = dimsAndData + sizeof(DynArrayDimensions);
}


static FORCE_INLINE void doGetEmptyDynArray(DynArray *array, const Type *type)
{
    array->type     = type;
    array->itemSize = array->type->base->size;

    static DynArrayDimensions dims = {.len = 0, .capacity = 0};
    array->data = (char *)(&dims) + sizeof(DynArrayDimensions);
}


static FORCE_INLINE void doAllocMap(HeapPages *pages, Map *map, const Type *type, Error *error)
{
    map->type      = type;
    map->root      = chunkAlloc(pages, type->base->size, type->base, NULL, error);
    map->root->len = 0;
}


static FORCE_INLINE void doRebalanceMapNodes(MapNode **parent, MapNode *child)
{
    // Rotate tree to swap parent and child nodes
    if (child == (*parent)->right)
    {
        (*parent)->right = child->left;
        child->left = (*parent);
    }
    else if (child == (*parent)->left)
    {
        (*parent)->left = child->right;
        child->right = (*parent);      
    }
    else
        return;

    (*parent) = child;
}


static FORCE_INLINE MapNode **doGetMapNode(Map *map, Slot key, bool createMissingNodes, HeapPages *pages, Error *error)
{
    if (UNLIKELY(!map || !map->root))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");

    MapNode **node = &map->root;

    while (*node)
    {
        int64_t keyDiff = 1;
        if ((*node)->key)
        {
            // Get key difference
            Slot nodeKey = {.ptrVal = (*node)->key};
            doDerefImpl(&nodeKey, typeMapKey(map->type)->kind, error);
            keyDiff = doCompare(key, nodeKey, typeMapKey(map->type), error);
        }

        MapNode **child = NULL;

        if (keyDiff > 0)
            child = &(*node)->right;
        else if (keyDiff < 0)
            child = &(*node)->left;
        else
            return node;

        // Rebalance as a randomized binary search tree (treap)
        if ((*node)->priority > 0 && (*child) && (*child)->priority > (*node)->priority)
            doRebalanceMapNodes(node, *child);
        else
            node = child;
    }

    if (createMissingNodes)
    {
        const Type *nodeType = map->type->base;
        *node = chunkAlloc(pages, nodeType->size, nodeType, NULL, error);
    }

    return node;
}


static FORCE_INLINE void *doGetMapNodeData(Map *map, Slot key, const Type *mapType, Fiber *fiber, HeapPages *pages, Error *error)
{
    if (UNLIKELY(!map))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");

    if (!map->root)
        doAllocMap(pages, map, mapType, error);

    const Type *keyType = typeMapKey(map->type);
    const Type *itemType = typeMapItem(map->type);

    MapNode *node = *doGetMapNode(map, key, true, pages, error);
    if (!node->data)
    {
        node->priority = (int64_t)rand() + 1;

        node->key  = chunkAlloc(pages, keyType->size,  keyType,  NULL, error);
        node->data = chunkAlloc(pages, itemType->size, itemType, NULL, error);

        doAssignImpl(node->key, key, keyType->kind, keyType->size, error);

        if (keyType->mayPointToStack)
            doCheckEscapes(fiber, node->key, keyType, error);

        map->root->len++;
    }

    return node->data;
}


static MapNode *doCopyMapNode(Map *map, MapNode *node, HeapPages *pages, Error *error)
{
    if (!node)
        return NULL;

    const Type *nodeType = map->type->base;
    MapNode *result = (MapNode *)chunkAlloc(pages, nodeType->size, nodeType, NULL, error);

    result->len = node->len;
    result->priority = node->priority;

    if (node->key)
    {
        const Type *keyType = typeMapKey(map->type);

        Slot srcKey = {.ptrVal = node->key};
        doDerefImpl(&srcKey, keyType->kind, error);

        result->key = chunkAlloc(pages, keyType->size, keyType, NULL, error);

        doAssignImpl(result->key, srcKey, keyType->kind, keyType->size, error);
    }

    if (node->data)
    {
        const Type *itemType = typeMapItem(map->type);

        Slot srcItem = {.ptrVal = node->data};
        doDerefImpl(&srcItem, itemType->kind, error);

        result->data = chunkAlloc(pages, itemType->size, itemType, NULL, error);

        doAssignImpl(result->data, srcItem, itemType->kind, itemType->size, error);
    }

    if (node->left)
        result->left = doCopyMapNode(map, node->left, pages, error);

    if (node->right)
        result->right = doCopyMapNode(map, node->right, pages, error);

    return result;
}


static void doGetMapKeysRecursively(const Map *map, const MapNode *node, void *keys, int *numKeys, Error *error)
{
    if (node->left)
        doGetMapKeysRecursively(map, node->left, keys, numKeys, error);

    if (node->key)
    {
        const Type *keyType = typeMapKey(map->type);
        void *destKey = (char *)keys + keyType->size * (*numKeys);

        Slot srcKey = {.ptrVal = node->key};
        doDerefImpl(&srcKey, keyType->kind, error);
        doAssignImpl(destKey, srcKey, keyType->kind, keyType->size, error);

        (*numKeys)++;
    }

    if (node->right)
        doGetMapKeysRecursively(map, node->right, keys, numKeys, error);
}


static FORCE_INLINE void doGetMapKeys(const Map *map, void *keys, Error *error)
{
    int numKeys = 0;
    doGetMapKeysRecursively(map, map->root, keys, &numKeys, error);
    if (UNLIKELY(numKeys != map->root->len))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Wrong number of map keys");
}


static void doGetMapNodesRecursively(const MapNode *node, const MapNode **nodes, int *numNodes)
{
    if (node->left)
        doGetMapNodesRecursively(node->left, nodes, numNodes);

    if (node->key)
        nodes[(*numNodes)++] = node;

    if (node->right)
        doGetMapNodesRecursively(node->right, nodes, numNodes);
}


static FORCE_INLINE void doGetMapNodes(const Map *map, const MapNode **nodes, Error *error)
{
    int numNodes = 0;
    doGetMapNodesRecursively(map->root, nodes, &numNodes);
    if (UNLIKELY(numNodes != map->root->len))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Wrong number of map nodes");
}


static FORCE_INLINE Fiber *doAllocFiber(Fiber *parent, const Closure *childClosure, const Type *fiberType, HeapPages *pages, Error *error)
{
    if (UNLIKELY(!childClosure || childClosure->entryOffset <= 0))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Called function is not defined");

    // Copy whole fiber context
    Fiber *child = chunkAlloc(pages, sizeof(Fiber), fiberType, NULL, error);
    chunkGetHeader(child)->kind = CHUNK_FIBER_DATA;

    *child = *parent;
    child->stack = chunkAlloc(pages, child->stackSize * sizeof(Slot), NULL, NULL, error);
    child->top = child->base = child->stack + child->stackSize - 1;

    child->parent = parent;
    child->id = ++parent->vm->lastFiberId;

    // Push upvalues
    child->top -= sizeof(Interface) / sizeof(Slot);
    *(Interface *)child->top = childClosure->upvalue;

    // Push 'return from fiber' signal instead of return address
    (--child->top)->intVal = RETURN_FROM_FIBER;

     // Call child fiber closure
    child->ip = childClosure->entryOffset;

    return child;
}


static FORCE_INLINE int doPrintIndented(char *buf, int maxLen, int depth, bool pretty, char ch)
{
    enum {INDENT_WIDTH = 4};

    int len = 0;

    switch (ch)
    {
        case '(':
        case '[':
        case '{':
        {
            len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%c", ch);
            if (pretty)
                len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "\n%*c", INDENT_WIDTH * (depth + 1), ' ');
            break;
        }

        case ')':
        case ']':
        case '}':
        {
            if (pretty)
            {
                if (depth > 0)
                    len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "\n%*c", INDENT_WIDTH * depth, ' ');
                else
                    len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "\n");
            }
            len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%c", ch);
            break;
        }

        case ' ':
        {
            if (pretty)
                len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "\n%*c", INDENT_WIDTH * (depth + 1), ' ');
            else
                len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), " ");
            break;
        }

        default: break;
    }

    return len;
}


static int doFillReprBuf(const Slot *slot, const Type *type, char *buf, int maxLen, int depth, bool pretty, bool dereferenced, Storage *storage, Error *error)
{
    enum {MAX_DEPTH = 20};

    int len = 0;

    if (depth == MAX_DEPTH)
    {
        len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "...");
        return len;
    }

    switch (type->kind)
    {
        case TYPE_VOID:     len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "void");                                                             break;
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:   len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%lld", (long long int)slot->intVal);                                break;
        case TYPE_UINT:     len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%llu", (unsigned long long int)slot->uintVal);                      break;
        case TYPE_BOOL:     len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), slot->intVal ? "true" : "false");                                    break;
        case TYPE_CHAR:
        {
            const char *format = (unsigned char)slot->intVal >= ' ' ? "'%c'" : "0x%02X";
            len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), format, (unsigned char)slot->intVal);
            break;
        }
        case TYPE_REAL32:
        case TYPE_REAL:     len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%lg", slot->realVal);                                               break;
        case TYPE_PTR:
        {
            len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%p", slot->ptrVal);

            if (dereferenced && slot->ptrVal && type->base->kind != TYPE_VOID)
            {
                Slot dataSlot = {.ptrVal = slot->ptrVal};
                doDerefImpl(&dataSlot, type->base->kind, error);

                len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), " -> ");
                len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '(');
                len += doFillReprBuf(&dataSlot, type->base, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);
                len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ')');
            }
            break;
        }
        case TYPE_STR:
        {
            doCheckStr((char *)slot->ptrVal, error);
            len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "\"%s\"", slot->ptrVal ? (char *)slot->ptrVal : "");
            break;
        }
        case TYPE_ARRAY:
        {
            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '[');

            char *itemPtr = slot->ptrVal;
            const int itemSize = type->base->size;

            for (int i = 0; i < type->numItems; i++)
            {
                Slot itemSlot = {.ptrVal = itemPtr};
                doDerefImpl(&itemSlot, type->base->kind, error);
                len += doFillReprBuf(&itemSlot, type->base, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);

                if (i < type->numItems - 1)
                    len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ' ');

                itemPtr += itemSize;
            }

            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ']');
            break;
        }

        case TYPE_DYNARRAY:
        {
            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '[');

            const DynArray *array = slot->ptrVal;
            if (array && array->data)
            {
                char *itemPtr = array->data;
                for (int i = 0; i < getDims(array)->len; i++)
                {
                    Slot itemSlot = {.ptrVal = itemPtr};
                    doDerefImpl(&itemSlot, type->base->kind, error);
                    len += doFillReprBuf(&itemSlot, type->base, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);

                    if (i < getDims(array)->len - 1)
                        len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ' ');

                    itemPtr += array->itemSize;
                }
            }

            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ']');
            break;
        }

        case TYPE_MAP:
        {
            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '{');

            Map *map = slot->ptrVal;
            if (map && map->root)
            {
                const Type *keyType = typeMapKey(map->type);
                const Type *itemType = typeMapItem(map->type);

                const MapNode **nodes = storageAdd(storage, map->root->len * sizeof(MapNode *));

                doGetMapNodes(map, nodes, error);

                for (int i = 0; i < map->root->len; i++)
                {
                    Slot keySlot = {.ptrVal = nodes[i]->key};
                    doDerefImpl(&keySlot, keyType->kind, error);
                    len += doFillReprBuf(&keySlot, keyType, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);

                    len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), ": ");

                    Slot itemSlot = {.ptrVal = nodes[i]->data};
                    doDerefImpl(&itemSlot, itemType->kind, error);
                    len += doFillReprBuf(&itemSlot, itemType, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);

                    if (i < map->root->len - 1)
                        len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ' ');
                }

                storageRemove(storage, nodes);
            }

            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '}');
            break;
        }


        case TYPE_STRUCT:
        case TYPE_CLOSURE:
        {
            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '{');

            bool skipNames = typeExprListStruct(type);

            for (int i = 0; i < type->numItems; i++)
            {
                Slot fieldSlot = {.ptrVal = (char *)slot->ptrVal + type->field[i]->offset};
                doDerefImpl(&fieldSlot, type->field[i]->type->kind, error);
                if (!skipNames)
                    len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%s: ", type->field[i]->name);
                len += doFillReprBuf(&fieldSlot, type->field[i]->type, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);

                if (i < type->numItems - 1)
                    len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ' ');
            }

            len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '}');
            break;
        }

        case TYPE_INTERFACE:
        {
            const Interface *interface = (Interface *)slot->ptrVal;
            if (interface->self)
            {
                Slot selfSlot = {.ptrVal = interface->self};
                doDerefImpl(&selfSlot, interface->selfType->base->kind, error);

                if (pretty)
                {
                    char selfTypeBuf[DEFAULT_STR_LEN + 1];
                    len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "%s", typeSpelling(NULL, interface->selfType->base, selfTypeBuf));
                    len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, '(');
                }

                len += doFillReprBuf(&selfSlot, interface->selfType->base, nonnull(buf, len), sizeLeft(buf, maxLen, len), depth + 1, pretty, dereferenced, storage, error);

                if (pretty)
                    len += doPrintIndented(nonnull(buf, len), sizeLeft(buf, maxLen, len), depth, pretty, ')');
            }
            else
                len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "null");
            break;
        }

        case TYPE_FIBER:    len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "fiber @ %p", slot->ptrVal);                break;
        case TYPE_FN:       len += snprintf(nonnull(buf, len), sizeLeft(buf, maxLen, len), "fn @ %lld", (long long int)slot->intVal);  break;
        default:            break;
    }

    return len;
}


static FORCE_INLINE int doPrintSlot(FILE *file, char *string, int maxLen, const char *format, Slot slot, TypeKind typeKind, Error *error)
{
    int len = -1;

    switch (typeKind)
    {
        case TYPE_VOID:         len = fsnprintf(file, string, maxLen, format);                               break;
        case TYPE_INT8:         len = fsnprintf(file, string, maxLen, format, (int8_t        )slot.intVal);  break;
        case TYPE_INT16:        len = fsnprintf(file, string, maxLen, format, (int16_t       )slot.intVal);  break;
        case TYPE_INT32:        len = fsnprintf(file, string, maxLen, format, (int32_t       )slot.intVal);  break;
        case TYPE_INT:          len = fsnprintf(file, string, maxLen, format,                 slot.intVal);  break;
        case TYPE_UINT8:        len = fsnprintf(file, string, maxLen, format, (uint8_t       )slot.intVal);  break;
        case TYPE_UINT16:       len = fsnprintf(file, string, maxLen, format, (uint16_t      )slot.intVal);  break;
        case TYPE_UINT32:       len = fsnprintf(file, string, maxLen, format, (uint32_t      )slot.intVal);  break;
        case TYPE_UINT:         len = fsnprintf(file, string, maxLen, format,                 slot.uintVal); break;
        case TYPE_BOOL:         len = fsnprintf(file, string, maxLen, format, (bool          )slot.intVal);  break;
        case TYPE_CHAR:         len = fsnprintf(file, string, maxLen, format, (unsigned char )slot.intVal);  break;
        case TYPE_REAL32:
        case TYPE_REAL:         len = fsnprintf(file, string, maxLen, format,                 slot.realVal); break;
        case TYPE_STR:
        {
            doCheckStr((char *)slot.ptrVal, error);
            len = fsnprintf(file, string, maxLen, format, slot.ptrVal ? (char *)slot.ptrVal : "");
            break;
        }
        default:                error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); break;
    }

    return len;
}


enum
{
    STACK_OFFSET_COUNT  = 3,
    STACK_OFFSET_STREAM = 2,
    STACK_OFFSET_FORMAT = 1,
    STACK_OFFSET_VALUE  = 0
};


static FORCE_INLINE void doBuiltinPrintf(Fiber *fiber, HeapPages *pages, bool isConsole, bool isString, Error *error)
{
    FILE *file = NULL;
    char *string = NULL;
    if (isString)
    {
        string = fiber->top[STACK_OFFSET_STREAM].ptrVal;
        if (!string)
            string = doGetEmptyStr();
    }
    else if (isConsole)
    {
        file = stdout;
    }
    else if (fiber->fileSystemEnabled)
    {
        const File *umkaFile = fiber->top[STACK_OFFSET_STREAM].ptrVal;
        if (umkaFile)
            file = umkaFile->stream;
    }

    if (UNLIKELY(!string && !file))
        error->runtimeHandler(error->context, ERR_RUNTIME, "printf destination is null");

    const char *format = fiber->top[STACK_OFFSET_FORMAT].ptrVal;
    if (!format)
        format = doGetEmptyStr();

    const int prevLen  = fiber->top[STACK_OFFSET_COUNT].intVal;

    Slot value = fiber->top[STACK_OFFSET_VALUE];        

    const Type *type = fiber->code[fiber->ip].type;
    TypeKind typeKind = type->kind;

    int formatLen = -1, typeLetterPos = -1;
    TypeKind expectedTypeKind = TYPE_NONE;
    FormatStringTypeSize formatStringTypeSize = FORMAT_SIZE_NORMAL;

    if (UNLIKELY(!typeFormatStringValid(format, &formatLen, &typeLetterPos, &expectedTypeKind, &formatStringTypeSize)))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Invalid format string");

    if (UNLIKELY(!typeCompatiblePrintf(expectedTypeKind, type->kind, true)))
    {
        char typeBuf[DEFAULT_STR_LEN + 1];
        error->runtimeHandler(error->context, ERR_RUNTIME, "Incompatible types %s and %s in printf", typeKindSpelling(expectedTypeKind), typeSpelling(NULL, type, typeBuf));
    }

    // Check overflow
    if (expectedTypeKind != TYPE_VOID)
    {
        Const arg;
        if (typeKindReal(expectedTypeKind))
            arg.realVal = value.realVal;
        else
            arg.intVal = value.intVal;

        if (UNLIKELY(typeConvOverflow(expectedTypeKind, type->kind, arg)))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Overflow of %s", typeKindSpelling(expectedTypeKind));
    }

    char curFormatBuf[DEFAULT_STR_LEN + 1];
    char *curFormat = curFormatBuf;

    const bool isCurFormatBufInHeap = formatLen + 1 > (int)sizeof(curFormatBuf);
    if (isCurFormatBufInHeap)
        curFormat = storageAdd(fiber->vm->storage, formatLen + 1);

    memcpy(curFormat, format, formatLen);
    curFormat[formatLen] = 0;

    // An integer is passed to C as the type given by the format specifier, since it has been checked to fit into that type
    if (typeKindIntegerOrEnum(expectedTypeKind))
        typeKind = expectedTypeKind;

    // Special case: %v formatter - convert argument of any type to its string representation
    char reprBuf[sizeof(StrDimensions) + DEFAULT_STR_LEN + 1];
    char *dimsAndRepr = reprBuf;

    bool isReprBufInHeap = false;

    const bool hasAnyTypeFormatter = expectedTypeKind == TYPE_INTERFACE && typeLetterPos >= 0 && typeLetterPos < formatLen;     // %v
    if (hasAnyTypeFormatter)
    {
        // %hhv -> %  s
        // %hv  -> % s
        // %v   -> %s
        // %lv  -> % s
        // %llv -> %  s

        curFormat[typeLetterPos] = 's';
        if (formatStringTypeSize != FORMAT_SIZE_NORMAL && typeLetterPos - 1 >= 0)
            curFormat[typeLetterPos - 1] = ' ';
        if ((formatStringTypeSize == FORMAT_SIZE_LONG_LONG || formatStringTypeSize == FORMAT_SIZE_SHORT_SHORT) && typeLetterPos - 2 >= 0)
            curFormat[typeLetterPos - 2] = ' ';

        const bool pretty = formatStringTypeSize == FORMAT_SIZE_LONG_LONG;
        const bool dereferenced = formatStringTypeSize == FORMAT_SIZE_LONG || formatStringTypeSize == FORMAT_SIZE_LONG_LONG;

        const int reprLen = doFillReprBuf(&value, type, NULL, 0, 0, pretty, dereferenced, fiber->vm->storage, error);  // Predict buffer length

        isReprBufInHeap = sizeof(StrDimensions) + reprLen + 1 > sizeof(reprBuf);
        if (isReprBufInHeap)
            dimsAndRepr = storageAdd(fiber->vm->storage, sizeof(StrDimensions) + reprLen + 1);

        StrDimensions dims = {.len = reprLen, .capacity = reprLen + 1};
        *(StrDimensions *)dimsAndRepr = dims;

        char *repr = dimsAndRepr + sizeof(StrDimensions);
        repr[reprLen] = 0;

        doFillReprBuf(&value, type, repr, reprLen + 1, 0, pretty, dereferenced, fiber->vm->storage, error);            // Fill buffer

        value.ptrVal = repr;
        typeKind = TYPE_STR;
    }

    // Predict buffer length for sprintf() and reallocate it if needed
    int len = 0;
    if (string)
    {
        len = doPrintSlot(NULL, string, 0, curFormat, value, typeKind, error);

        const bool inPlace = getStrDims(string)->capacity >= prevLen + len + 1;
        if (inPlace)
        {
            getStrDims(string)->len = prevLen + len;
        }
        else
        {
            char *newString = doAllocStr(pages, prevLen + len, error);
            memcpy(newString, string, prevLen);
            newString[prevLen] = 0;

            string = newString;
        }

        len = doPrintSlot(NULL, string + prevLen, len + 1, curFormat, value, typeKind, error);
    }
    else
    {
        len = doPrintSlot(file, NULL, INT_MAX, curFormat, value, typeKind, error);
    }

    fiber->top[STACK_OFFSET_FORMAT].ptrVal = (char *)fiber->top[STACK_OFFSET_FORMAT].ptrVal + formatLen;
    fiber->top[STACK_OFFSET_COUNT].intVal += len;
    if (isString)
        fiber->top[STACK_OFFSET_STREAM].ptrVal = string;

    fiber->top++;   // Remove value

    if (isCurFormatBufInHeap)
        storageRemove(fiber->vm->storage, curFormat);

    if (isReprBufInHeap)
        storageRemove(fiber->vm->storage, dimsAndRepr);
}


static FORCE_INLINE void doBuiltinScanf(Fiber *fiber, HeapPages *pages, bool isConsole, bool isString, Error *error)
{
    FILE *file = NULL;
    char *string = NULL;
    if (isString)
    {
        string = fiber->top[STACK_OFFSET_STREAM].ptrVal;
    }
    else if (isConsole)
    {
        file = stdin;
    }
    else if (fiber->fileSystemEnabled)
    {
        const File *umkaFile = fiber->top[STACK_OFFSET_STREAM].ptrVal;
        if (umkaFile)
            file = umkaFile->stream;
    }

    if (UNLIKELY(!string && !file))
        error->runtimeHandler(error->context, ERR_RUNTIME, "scanf source is null");
        
    const char *format = fiber->top[STACK_OFFSET_FORMAT].ptrVal;
    if (!format)
        format = doGetEmptyStr();

    Slot value = fiber->top[STACK_OFFSET_VALUE];        

    const Type *type = fiber->code[fiber->ip].type;
    TypeKind typeKind = type->kind;

    int formatLen = -1, typeLetterPos = -1;
    TypeKind expectedTypeKind = TYPE_NONE;
    FormatStringTypeSize formatStringTypeSize = FORMAT_SIZE_NORMAL;

    if (UNLIKELY(!typeFormatStringValid(format, &formatLen, &typeLetterPos, &expectedTypeKind, &formatStringTypeSize)))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Invalid format string");

    if (UNLIKELY(!typeCompatibleScanf(expectedTypeKind, typeKind, true)))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Incompatible types %s and %s in scanf", typeKindSpelling(expectedTypeKind), typeKindSpelling(typeKind));

    char curFormatBuf[DEFAULT_STR_LEN + 1];
    char *curFormat = curFormatBuf;

    const bool isCurFormatBufInHeap = formatLen + 2 + 1 > (int)sizeof(curFormatBuf);                   // + 2 for "%n"
    if (isCurFormatBufInHeap)
        curFormat = storageAdd(fiber->vm->storage, formatLen + 2 + 1);

    memcpy(curFormat, format, formatLen);
    curFormat[formatLen + 0] = '%';
    curFormat[formatLen + 1] = 'n';
    curFormat[formatLen + 2] = '\0';

    int len = 0, cnt = 0;

    if (typeKind == TYPE_VOID)
    {
        cnt = fsscanf(file, string, curFormat, &len);
    }
    else
    {
        if (UNLIKELY(!value.ptrVal))
            error->runtimeHandler(error->context, ERR_RUNTIME, "scanf destination is null");

        // Strings need special handling, as the required buffer size is unknown
        if (typeKind == TYPE_STR)
        {
            char *src = fsscanfString(fiber->vm->storage, file, string, &len);
            char **dest = (char **)value.ptrVal;

            // Allocate new string
            *dest = doAllocStr(pages, strlen(src), error);
            strcpy(*dest, src);
            storageRemove(fiber->vm->storage, src);

            cnt = (*dest)[0] ? 1 : 0;
        }
        else
        {
            cnt = fsscanf(file, string, curFormat, (void *)value.ptrVal, &len);
        }
    }

    fiber->top[STACK_OFFSET_FORMAT].ptrVal = (char *)fiber->top[STACK_OFFSET_FORMAT].ptrVal + formatLen;
    fiber->top[STACK_OFFSET_COUNT].intVal += cnt;
    if (isString)
        fiber->top[STACK_OFFSET_STREAM].ptrVal = (char *)fiber->top[STACK_OFFSET_STREAM].ptrVal + len;

    fiber->top++;   // Remove value

    if (isCurFormatBufInHeap)
        storageRemove(fiber->vm->storage, curFormat);
}


// fn new(type: Type [, expr: type]): ^type
static FORCE_INLINE void doBuiltinNew(Fiber *fiber, HeapPages *pages, Error *error)
{
    const Type *type = fiber->code[fiber->ip].type;

    (--fiber->top)->ptrVal = chunkAlloc(pages, type->size, type, NULL, error);
}


// fn make(type: Type, len: int): type
// fn make(type: Type): type
// fn make(type: Type, childFunc: fn()): type
static FORCE_INLINE void doBuiltinMake(Fiber *fiber, HeapPages *pages, Error *error)
{
    const Type *type = fiber->code[fiber->ip].type;

    if (type->kind == TYPE_DYNARRAY)
    {
        DynArray *result = (DynArray *)(fiber->top++)->ptrVal;
        int64_t len = (fiber->top++)->intVal;

        doAllocDynArray(pages, result, type, len, true, error);
        (--fiber->top)->ptrVal = result;
    }
    else if (type->kind == TYPE_MAP)
    {
        Map *result = (Map *)(fiber->top++)->ptrVal;

        doAllocMap(pages, result, type, error);
        (--fiber->top)->ptrVal = result;
    }
    else if (type->kind == TYPE_FIBER)
    {
        const Closure *childClosure = (fiber->top++)->ptrVal;

        Fiber *result = doAllocFiber(fiber, childClosure, type, pages, error);
        (--fiber->top)->ptrVal = result;
    }
    else
        error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type");
}


// fn makefromarr(src: [...]ItemType, len: int): []ItemType
static FORCE_INLINE void doBuiltinMakeFromArr(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *dest = (fiber->top++)->ptrVal;
    const int64_t len = (fiber->top++)->intVal;
    const void *src = (fiber->top++)->ptrVal;

    const Type *destType = fiber->code[fiber->ip].type;

    doAllocDynArray(pages, dest, destType, len, true, error);
    memcpy(dest->data, src, getDims(dest)->len * dest->itemSize);

    if (destType->base->mayPointToStack)
        for (int64_t i = 0; i < getDims(dest)->len; i++)
            doCheckEscapes(fiber, (char *)dest->data + i * dest->itemSize, destType->base, error);

    (--fiber->top)->ptrVal = dest;
}


// fn makefromstr(src: str): []char | []uint8
static FORCE_INLINE void doBuiltinMakeFromStr(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *dest  = (fiber->top++)->ptrVal;
    const char *src = (fiber->top++)->ptrVal;

    const Type *destType = fiber->code[fiber->ip].type;

    if (!src)
        src = doGetEmptyStr();

    doAllocDynArray(pages, dest, destType, getStrDims(src)->len, true, error);
    memcpy(dest->data, src, getDims(dest)->len);

    (--fiber->top)->ptrVal = dest;
}


// fn makearr(src: []ItemType): [...]ItemType
static FORCE_INLINE void doBuiltinMakeArr(Fiber *fiber, Error *error)
{
    void *dest = (fiber->top++)->ptrVal;
    const DynArray *src = (fiber->top++)->ptrVal;

    const Type *destType = fiber->code[fiber->ip].type;

    if (UNLIKELY(!src))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    memset(dest, 0, destType->size);

    if (src->data)
    {
        if (UNLIKELY(getDims(src)->len > destType->numItems))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is too long");

        memcpy(dest, src->data, getDims(src)->len * src->itemSize);
    }

    (--fiber->top)->ptrVal = dest;
}


// fn makestr(src: char | []char | []uint8): str
static FORCE_INLINE void doBuiltinMakeStr(Fiber *fiber, HeapPages *pages, Error *error)
{
    char *dest = doGetEmptyStr();

    const Type *type = fiber->code[fiber->ip].type;
    if (type->kind == TYPE_CHAR)
    {
        // Character to string
        const char src = (char)((fiber->top++)->intVal);

        if (src)
        {
            dest = doAllocStr(pages, 1, error);
            dest[0] = src;
            dest[1] = 0;
        }
    }
    else
    {
        // Dynamic array to string
        const DynArray *src = (fiber->top++)->ptrVal;

        if (UNLIKELY(!src))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

        if (src->data)
        {
            int64_t len = 0;
            while (len < getDims(src)->len && ((const char *)src->data)[len])
                len++;

            dest = doAllocStr(pages, len, error);
            memcpy(dest, src->data, len);
        }
    }

    (--fiber->top)->ptrVal = dest;
}


// fn copy(s: str): str
static FORCE_INLINE void doBuiltinCopyStr(Fiber *fiber, HeapPages *pages, Error *error)
{
    const char *str = (fiber->top++)->ptrVal;
    char *result = NULL;

    if (str)
    {
        doCheckStr(str, error);
        result = doAllocStr(pages, getStrDims(str)->len, error);
        strcpy(result, str);
    }

    (--fiber->top)->ptrVal = result;
}


// fn copy(array: [] type): [] type
static FORCE_INLINE void doBuiltinCopyDynArray(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *result = (DynArray *)(fiber->top++)->ptrVal;
    DynArray *array  = (DynArray *)(fiber->top++)->ptrVal;

    if (UNLIKELY(!array))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    *result = *array;

    if (array->data)
    {
        doAllocDynArray(pages, result, array->type, getDims(array)->len, true, error);
        memmove((char *)result->data, (char *)array->data, getDims(array)->len * array->itemSize);
        doCheckCopiedItemEscapes(fiber, array->data, result->data, array->type->base, getDims(array)->len, error);
    }

    (--fiber->top)->ptrVal = result;
}


// fn copy(m: map [keyType] type): map [keyType] type
static FORCE_INLINE void doBuiltinCopyMap(Fiber *fiber, HeapPages *pages, Error *error)
{
    Map *result = (Map *)(fiber->top++)->ptrVal;
    Map *map    = (Map *)(fiber->top++)->ptrVal;

    if (UNLIKELY(!map))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");

    if (!map->root)
        *result = *map;
    else
    {
        result->type = map->type;
        result->root = doCopyMapNode(map, map->root, pages, error);
    }

    (--fiber->top)->ptrVal = result;
}


static FORCE_INLINE void doBuiltinCopy(Fiber *fiber, HeapPages *pages, Error *error)
{
    const Type *type = fiber->code[fiber->ip].type;
    
    if (type->kind == TYPE_STR)
        doBuiltinCopyStr(fiber, pages, error);
    else if (type->kind == TYPE_DYNARRAY)
        doBuiltinCopyDynArray(fiber, pages, error);
    else
        doBuiltinCopyMap(fiber, pages, error);
}


// fn append(array: [] type, item: (^type | [] type), single: bool): [] type
static FORCE_INLINE void doBuiltinAppend(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *result = (DynArray *)(fiber->top++)->ptrVal;
    bool single      = (bool      )(fiber->top++)->intVal;
    void *item       = (fiber->top++)->ptrVal;
    DynArray *array  = (DynArray *)(fiber->top++)->ptrVal;

    const Type *arrayType  = fiber->code[fiber->ip].type;

    if (UNLIKELY(!array))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    if (!array->data)
        doGetEmptyDynArray(array, arrayType);

    void *rhs = item;
    int64_t rhsLen = 1;

    if (!single)
    {
        DynArray *rhsArray = item;

        if (UNLIKELY(!rhsArray))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

        if (!rhsArray->data)
            doGetEmptyDynArray(rhsArray, arrayType);

        rhs = rhsArray->data;
        rhsLen = getDims(rhsArray)->len;
    }

    int64_t newLen = getDims(array)->len + rhsLen;

    if (newLen <= getDims(array)->capacity)
    {
        *result = *array;

        memmove((char *)result->data + getDims(array)->len * array->itemSize, (char *)rhs, rhsLen * array->itemSize);

        getDims(result)->len = newLen;
    }
    else
    {
        doAllocDynArray(pages, result, array->type, newLen, true, error);

        memmove((char *)result->data, (char *)array->data, getDims(array)->len * array->itemSize);
        memmove((char *)result->data + getDims(array)->len * array->itemSize, (char *)rhs, rhsLen * array->itemSize);

        doCheckCopiedItemEscapes(fiber, array->data, result->data, arrayType->base, getDims(array)->len, error);
    }

    if (arrayType->base->mayPointToStack)
        for (int64_t i = newLen - rhsLen; i < newLen; i++)
            doCheckEscapes(fiber, (char *)result->data + i * array->itemSize, arrayType->base, error);

    (--fiber->top)->ptrVal = result;
}


// fn insert(array: [] type, index: int, item: type): [] type
static FORCE_INLINE void doBuiltinInsert(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *result = (DynArray *)(fiber->top++)->ptrVal;
    void *item       = (fiber->top++)->ptrVal;
    int64_t index    = (fiber->top++)->intVal;
    DynArray *array  = (DynArray *)(fiber->top++)->ptrVal;

    const Type *arrayType  = fiber->code[fiber->ip].type;

    if (UNLIKELY(!array))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    if (!array->data)
        doGetEmptyDynArray(array, arrayType);

    if (UNLIKELY(index < 0 || index > getDims(array)->len))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Index %lld is out of range 0...%lld", index, getDims(array)->len);

    if (getDims(array)->len + 1 <= getDims(array)->capacity)
    {
        *result = *array;

        memmove((char *)result->data + (index + 1) * result->itemSize, (char *)result->data + index * result->itemSize, (getDims(array)->len - index) * result->itemSize);
        memmove((char *)result->data + index * result->itemSize, (char *)item, result->itemSize);

        getDims(result)->len++;
    }
    else
    {
        doAllocDynArray(pages, result, array->type, getDims(array)->len + 1, true, error);

        memmove((char *)result->data, (char *)array->data, index * result->itemSize);
        memmove((char *)result->data + (index + 1) * result->itemSize, (char *)array->data + index * result->itemSize, (getDims(array)->len - index) * result->itemSize);
        memmove((char *)result->data + index * result->itemSize, (char *)item, result->itemSize);

        doCheckCopiedItemEscapes(fiber, array->data, result->data, arrayType->base, getDims(array)->len + 1, error);
    }

    if (arrayType->base->mayPointToStack)
        doCheckEscapes(fiber, (char *)result->data + index * result->itemSize, arrayType->base, error);

    (--fiber->top)->ptrVal = result;
}


// fn delete(array: [] type, index: int): [] type
static FORCE_INLINE void doBuiltinDeleteDynArray(Fiber *fiber, Error *error)
{
    DynArray *result = (DynArray *)(fiber->top++)->ptrVal;
    int64_t index    =             (fiber->top++)->intVal;
    DynArray *array  = (DynArray *)(fiber->top++)->ptrVal;

    if (UNLIKELY(!array || !array->data))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    if (UNLIKELY(index < 0 || index > getDims(array)->len - 1))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Index %lld is out of range 0...%lld", index, getDims(array)->len - 1);

    *result = *array;

    memmove((char *)result->data + index * result->itemSize, (char *)result->data + (index + 1) * result->itemSize, (getDims(array)->len - index - 1) * result->itemSize);

    getDims(result)->len--;

    (--fiber->top)->ptrVal = result;
}


// fn delete(m: map [keyType] type, key: keyType): map [keyType] type
static FORCE_INLINE void doBuiltinDeleteMap(Fiber *fiber, Error *error)
{
    Map *result = (Map *)(fiber->top++)->ptrVal;
    Slot key    = *fiber->top++;
    Map *map    = (Map *)(fiber->top++)->ptrVal;

    if (!map || !map->root)
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");

    MapNode **nodeInParent = doGetMapNode(map, key, false, NULL, error);
    MapNode *node = *nodeInParent;

    if (node)
    {
        if (node->left && !node->right)
            *nodeInParent = node->left;
        else if (!node->left && node->right)
            *nodeInParent = node->right;
        else if (node->left && node->right)
        {
            MapNode **successorInParent = &node->right;
            while ((*successorInParent)->left)
                successorInParent = &(*successorInParent)->left;

            MapNode *successor = *successorInParent;
            *successorInParent = successor->right;

            successor->left = node->left;
            successor->right = node->right;

            *nodeInParent = successor;
        }
        else
            *nodeInParent = NULL;

        node->left = NULL;
        node->right = NULL;

        if (UNLIKELY(--map->root->len < 0))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Map length is negative");
    }

    result->type = map->type;
    result->root = map->root;

    (--fiber->top)->ptrVal = result;
}


static FORCE_INLINE void doBuiltinDelete(Fiber *fiber, Error *error)
{
    const Type *type  = fiber->code[fiber->ip].type;
    if (type->kind == TYPE_DYNARRAY)
        doBuiltinDeleteDynArray(fiber, error);
    else
        doBuiltinDeleteMap(fiber, error);
}


// fn slice(array: [] type | str, startIndex [, endIndex]: int): [] type | str
static FORCE_INLINE void doBuiltinSlice(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *result   = (DynArray *)(fiber->top++)->ptrVal;
    int64_t endIndex   = (fiber->top++)->intVal;
    int64_t startIndex = (fiber->top++)->intVal;
    void *arg          = (fiber->top++)->ptrVal;

    const Type *argType  = fiber->code[fiber->ip].type;

    DynArray *array = NULL;
    const char *str = NULL;
    int64_t len = 0;

    if (result)
    {
        // Dynamic array
        array = (DynArray *)arg;

        if (UNLIKELY(!array))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

        if (!array->data)
            doGetEmptyDynArray(array, argType);

        len = getDims(array)->len;
    }
    else
    {
        // String
        str = (const char *)arg;
        if (!str)
            str = doGetEmptyStr();

        len = getStrDims(str)->len;
    }

    // Missing end index means the end of the array
    if (endIndex == INT_MIN)
        endIndex = len;

    // Negative end index is counted from the end of the array
    if (endIndex < 0)
        endIndex += len;

    if (UNLIKELY(startIndex < 0))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Index %lld is out of range 0...%lld", startIndex, len);

    if (UNLIKELY(endIndex < startIndex || endIndex > len))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Index %lld is out of range %lld...%lld", endIndex, startIndex, len);

    if (result)
    {
        // Dynamic array
        doAllocDynArray(pages, result, array->type, endIndex - startIndex, true, error);

        memcpy((char *)result->data, (char *)array->data + startIndex * result->itemSize, getDims(result)->len * result->itemSize);
        doCheckCopiedItemEscapes(fiber, array->data, result->data, array->type->base, getDims(result)->len, error);

        (--fiber->top)->ptrVal = result;
    }
    else
    {
        // String
        char *substr = doAllocStr(pages, endIndex - startIndex, error);
        memcpy(substr, &str[startIndex], endIndex - startIndex);
        substr[endIndex - startIndex] = 0;

        (--fiber->top)->ptrVal = substr;
    }
}


// fn sort(array: [] type, compare: fn (a, b: ^type): int)
typedef struct
{
    Fiber *fiber;
    Closure *compare;
} CompareContext;


static int qsortCompare(const void *a, const void *b, void *context)
{
    Fiber *fiber = ((CompareContext *)context)->fiber;
    const Closure *compare  = ((CompareContext *)context)->compare;

    // Push upvalues
    fiber->top -= sizeof(Interface) / sizeof(Slot);
    *(Interface *)fiber->top = compare->upvalue;

    // Push pointers to values to be compared
    (--fiber->top)->ptrVal = (void *)a;

    (--fiber->top)->ptrVal = (void *)b;

    // Push 'return from VM' signal as return address
    (--fiber->top)->intVal = RETURN_FROM_VM;

    // Call the compare function
    int ip = fiber->ip;
    fiber->ip = compare->entryOffset;
    vmLoop(fiber->vm);
    fiber->ip = ip;

    return fiber->reg[REG_RESULT].intVal;
}


static FORCE_INLINE void doBuiltinSort(Fiber *fiber, Error *error)
{
    Closure *compare = fiber->top[1].ptrVal;
    DynArray *array = fiber->top[2].ptrVal;

    if (UNLIKELY(!array))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    if (UNLIKELY(!compare || compare->entryOffset <= 0))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Called function is not defined");

    if (array->data && getDims(array)->len > 0)
    {
        CompareContext context = {fiber, compare};

        const int numTempSlots = align(array->itemSize, sizeof(Slot)) / sizeof(Slot);
        if (UNLIKELY(fiber->top - numTempSlots - fiber->stack < MEM_MIN_FREE_STACK))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Stack overflow");

        fiber->top -= numTempSlots;

        qsortEx((char *)array->data, (char *)array->data + array->itemSize * (getDims(array)->len - 1), array->itemSize, qsortCompare, &context, fiber->top);

        fiber->top += numTempSlots;
    }

    fiber->top += 3;
}


// fn sort(array: [] type, ascending: bool [, ident])
typedef struct
{
    const Type *itemType;
    int64_t offset;
    bool ascending;
    Error *error;
} FastCompareContext;


static int qsortFastCompare(const void *a, const void *b, void *context)
{
    FastCompareContext *fastCompareContext = (FastCompareContext *)context;

    const Type *itemType = fastCompareContext->itemType;
    const int sign = fastCompareContext->ascending ? 1 : -1;
    Error *error = fastCompareContext->error;

    Slot lhsItem = {.ptrVal = (char *)a + fastCompareContext->offset};
    Slot rhsItem = {.ptrVal = (char *)b + fastCompareContext->offset};

    doDerefImpl(&lhsItem, itemType->kind, error);
    doDerefImpl(&rhsItem, itemType->kind, error);

    const int64_t itemDiff = doCompare(lhsItem, rhsItem, itemType, error); 
    return itemDiff == 0 ? 0 : itemDiff > 0 ? sign : -sign;   
}


static FORCE_INLINE void doBuiltinSortFast(Fiber *fiber, Error *error)
{
    const int64_t offset = (fiber->top++)->intVal;
    const bool ascending = (bool)(fiber->top++)->intVal;
    DynArray *array = (DynArray *)(fiber->top++)->ptrVal;
    const Type *itemType = fiber->code[fiber->ip].type;

    if (UNLIKELY(!array))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    if (array->data && getDims(array)->len > 0)
    {
        FastCompareContext context = {itemType, offset, ascending, error};

        const int numTempSlots = align(array->itemSize, sizeof(Slot)) / sizeof(Slot);
        if (UNLIKELY(fiber->top - numTempSlots - fiber->stack < MEM_MIN_FREE_STACK))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Stack overflow");

        fiber->top -= numTempSlots;

        qsortEx((char *)array->data, (char *)array->data + array->itemSize * (getDims(array)->len - 1), array->itemSize, qsortFastCompare, &context, fiber->top);

        fiber->top += numTempSlots;
    }
}


static FORCE_INLINE void doBuiltinLen(Fiber *fiber, Error *error)
{
    switch (fiber->code[fiber->ip].typeKind)
    {
        // Done at compile time for arrays
        case TYPE_DYNARRAY:
        {
            const DynArray *array = fiber->top->ptrVal;
            if (UNLIKELY(!array))
                error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

            fiber->top->intVal = array->data ? getDims(array)->len : 0;
            break;
        }
        case TYPE_STR:
        {
            const char *str = fiber->top->ptrVal;
            doCheckStr(str, error);
            fiber->top->intVal = str ? getStrDims(str)->len : 0;
            break;
        }
        case TYPE_MAP:
        {
            const Map *map = fiber->top->ptrVal;
            if (UNLIKELY(!map))
                error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");

            fiber->top->intVal =  map->root ? map->root->len : 0;
            break;
        }
        default:
            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;
    }
}


static FORCE_INLINE void doBuiltinCap(Fiber *fiber, Error *error)
{
    switch (fiber->code[fiber->ip].typeKind)
    {
        case TYPE_DYNARRAY:
        {
            const DynArray *array = fiber->top->ptrVal;
            if (UNLIKELY(!array))
                error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

            fiber->top->intVal = array->data ? getDims(array)->capacity : 0; 
            break;           
        }
        case TYPE_STR:
        {
            const char *str = fiber->top->ptrVal;
            doCheckStr(str, error);
            fiber->top->intVal = str ? getStrDims(str)->capacity : 0;
            break;
        }
        default:
            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;        
    }
}


static FORCE_INLINE void doBuiltinValid(Fiber *fiber, Error *error)
{
    bool isValid = true;

    switch (fiber->code[fiber->ip].typeKind)
    {
        case TYPE_DYNARRAY:
        {
            const DynArray *array = fiber->top->ptrVal;
            isValid = array && array->data;
            break;
        }
        case TYPE_MAP:
        {
            const Map *map = fiber->top->ptrVal;
            isValid = map && map->root;
            break;
        }
        case TYPE_INTERFACE:
        {
            const Interface *interface = fiber->top->ptrVal;
            isValid = interface && interface->self;
            break;
        }
        case TYPE_FN:
        {
            const int entryOffset = fiber->top->intVal;
            isValid = entryOffset > 0;
            break;
        }
        case TYPE_CLOSURE:
        {
            const Closure *closure = fiber->top->ptrVal;
            isValid = closure && closure->entryOffset > 0;
            break;
        }
        case TYPE_FIBER:
        {
            const Fiber *child = fiber->top->ptrVal;
            isValid = child && child->alive;
            break;
        }
        default:
            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;
    }

    fiber->top->intVal = isValid;
}


// fn validkey(m: map [keyType] type, key: keyType): bool
static FORCE_INLINE void doBuiltinValidKey(Fiber *fiber, Error *error)
{
    Slot key  = *fiber->top++;
    Map *map  = (fiber->top++)->ptrVal;

    if (UNLIKELY(!map))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");

    bool isValid = false;

    if (map->root)
    {
        const MapNode *node = *doGetMapNode(map, key, false, NULL, error);
        isValid = node && node->data;
    }

    (--fiber->top)->intVal = isValid;
}


// fn keys(m: map [keyType] type): []keyType
static FORCE_INLINE void doBuiltinKeys(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *result = (fiber->top++)->ptrVal;
    const Map *map = (fiber->top++)->ptrVal;

    if (UNLIKELY(!map))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");    

    const Type *resultType = fiber->code[fiber->ip].type;

    const int64_t len = map->root ? map->root->len : 0;
    doAllocDynArray(pages, result, resultType, len, false, error);

    if (len > 0)
        doGetMapKeys(map, result->data, error);

    (--fiber->top)->ptrVal = result;
}


// fn keysvals(m: map [keyType] type): []struct {#key: keyType; #data: ^type}
static FORCE_INLINE void doBuiltinKeysVals(Fiber *fiber, HeapPages *pages, Error *error)
{
    DynArray *result = (fiber->top++)->ptrVal;
    const Map *map = (fiber->top++)->ptrVal;

    if (UNLIKELY(!map))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Map is null");    

    const Type *resultType = fiber->code[fiber->ip].type;
    const Type *pairType = resultType->base;

    const Field *keyField = pairType->field[0];
    const Field *dataField = pairType->field[1];

    const int64_t len = map->root ? map->root->len : 0;
    doAllocDynArray(pages, result, resultType, len, false, error);

    if (len > 0)
    {
        const MapNode **nodes = storageAdd(fiber->vm->storage, len * sizeof(MapNode *));

        doGetMapNodes(map, nodes, error);

        for (int i = 0; i < len; i++)
        {
            char *pair = (char *)result->data + i * pairType->size;

            Slot keySlot = {.ptrVal = nodes[i]->key};
            doDerefImpl(&keySlot, keyField->type->kind, error);
            doAssignImpl(pair + keyField->offset, keySlot, keyField->type->kind, keyField->type->size, error);

            *(void **)(pair + dataField->offset) = nodes[i]->data;
        }

        storageRemove(fiber->vm->storage, nodes);
    }

    (--fiber->top)->ptrVal = result;
}


// fn resume([child: fiber])
static FORCE_INLINE void doBuiltinResume(Fiber *fiber, Fiber **newFiber, Error *error)
{
    Fiber *child = (fiber->top++)->ptrVal;
    if (child && child->alive)
        *newFiber = child;
    else if (!child && fiber->parent)
        *newFiber = fiber->parent;
    else
        *newFiber = fiber;
}


// fn gc()
static FORCE_INLINE void doBuiltinGc(Fiber *fiber)
{
    vmCollectGarbage(fiber->vm);
}


// fn memusage(): int
static FORCE_INLINE void doBuiltinMemUsage(Fiber *fiber, HeapPages *pages)
{
    (--fiber->top)->intVal = pages->occupiedSize;
}


// fn exit(code: int, msg: str = "")
static FORCE_INLINE void doBuiltinExit(Fiber *fiber, Error *error)
{
    fiber->alive = false;
    const char *msg = (fiber->top++)->ptrVal;

    error->runtimeHandler(error->context, fiber->top->intVal, "%s", msg);
}


static FORCE_INLINE void doPush(Fiber *fiber, Error *error)
{
    (--fiber->top)->intVal = fiber->code[fiber->ip].operand.intVal;
    fiber->ip++;
}


static FORCE_INLINE void doPushGlobal(Fiber *fiber, Error *error)
{
    (--fiber->top)->ptrVal = fiber->code[fiber->ip].operand.ptrVal;
    doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);
    fiber->ip++;
}


static FORCE_INLINE void doPushZero(Fiber *fiber, Error *error)
{
    const int64_t slots = fiber->code[fiber->ip].operand.intVal;

    if (UNLIKELY(fiber->top - slots - fiber->stack < MEM_MIN_FREE_STACK))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Stack overflow");

    fiber->top -= slots;
    memset(fiber->top, 0, slots * sizeof(Slot));

    fiber->ip++;
}


static FORCE_INLINE void doPushLocalPtr(Fiber *fiber)
{
    (--fiber->top)->ptrVal = (int8_t *)fiber->base + fiber->code[fiber->ip].operand.intVal;
    fiber->ip++;
}


static FORCE_INLINE void doPushLocalPtrZero(Fiber *fiber)
{
    (--fiber->top)->ptrVal = (int8_t *)fiber->base + fiber->code[fiber->ip].operand.int32Val[0];
    const int size = fiber->code[fiber->ip].operand.int32Val[1];
    memset(fiber->top->ptrVal, 0, size);
    fiber->ip++;
}


static FORCE_INLINE void doPushLocal(Fiber *fiber, Error *error)
{
    (--fiber->top)->ptrVal = (int8_t *)fiber->base + fiber->code[fiber->ip].operand.intVal;
    doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);
    fiber->ip++;
}


static FORCE_INLINE void doPushReg(Fiber *fiber)
{
    (--fiber->top)->intVal = fiber->reg[fiber->code[fiber->ip].operand.intVal].intVal;
    fiber->ip++;
}


static FORCE_INLINE void doPushUpvalue(Fiber *fiber, Error *error)
{
    Closure *closure = (fiber->top++)->ptrVal;

    (--fiber->top)->intVal = closure->entryOffset;
    (--fiber->top)->ptrVal = &closure->upvalue;

    fiber->ip++;
}


static FORCE_INLINE void doPop(Fiber *fiber)
{
    fiber->top += fiber->code[fiber->ip].operand.intVal;
    fiber->ip++;
}


static FORCE_INLINE void doPopReg(Fiber *fiber)
{
    fiber->reg[fiber->code[fiber->ip].operand.intVal].intVal = (fiber->top++)->intVal;
    fiber->ip++;
}


static FORCE_INLINE void doPopLocal(Fiber *fiber, Error *error)
{
    void *lhs = (int8_t *)fiber->base + fiber->code[fiber->ip].operand.intVal;
    const Slot rhs = *fiber->top++;
    const Type *type = fiber->code[fiber->ip].type;

    doAssignImpl(lhs, rhs, type->kind, type->size, error);

    if (type->mayPointToStack && (lhs < (void *)fiber->top || lhs >= (void *)fiber->base))
        doCheckEscapes(fiber, lhs, type, error);

    fiber->ip++;
}


static FORCE_INLINE void doDup(Fiber *fiber)
{
    const Slot val = *fiber->top;
    *(--fiber->top) = val;
    fiber->ip++;
}


static FORCE_INLINE void doSwap(Fiber *fiber)
{
    doSwapImpl(fiber->top);
    fiber->ip++;
}


static FORCE_INLINE void doZero(Fiber *fiber)
{
    void *ptr = (fiber->top++)->ptrVal;
    const int64_t size = fiber->code[fiber->ip].operand.intVal;
    memset(ptr, 0, size);
    fiber->ip++;
}


static FORCE_INLINE void doDeref(Fiber *fiber, Error *error)
{
    doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);
    fiber->ip++;
}


static FORCE_INLINE void doAssign(Fiber *fiber, bool swap, Error *error)
{
    Slot rhs;
    void *lhs;
    
    if (swap)
    {
        lhs = (fiber->top++)->ptrVal;
        rhs = *fiber->top++; 
    }
    else
    {
        rhs = *fiber->top++;
        lhs = (fiber->top++)->ptrVal;        
    }

    const Type *type = fiber->code[fiber->ip].type;

    doAssignImpl(lhs, rhs, type->kind, type->size, error);

    if (type->mayPointToStack && (lhs < (void *)fiber->top || lhs >= (void *)fiber->base))
        doCheckEscapes(fiber, lhs, type, error);

    fiber->ip++;
}


static FORCE_INLINE void doAssignParam(Fiber *fiber, Error *error)
{
    const Slot rhs = *fiber->top;

    const int64_t paramSize = fiber->code[fiber->ip].operand.intVal;
    const int64_t paramSlots = align(paramSize, sizeof(Slot)) / sizeof(Slot);
    if (paramSlots != 1)
    {
        if (UNLIKELY(fiber->top - (paramSlots - 1) - fiber->stack < MEM_MIN_FREE_STACK))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Stack overflow");

        fiber->top -= paramSlots - 1;
    }

    doAssignImpl(fiber->top, rhs, fiber->code[fiber->ip].typeKind, paramSize, error);
    fiber->ip++;
}


static FORCE_INLINE void doUnary(Fiber *fiber, Error *error)
{
    const TokenKind op = fiber->code[fiber->ip].tokKind;
    const Type *type = fiber->code[fiber->ip].type;

    Slot *slot = fiber->top;

    if (UNLIKELY((op == TOK_PLUSPLUS || op == TOK_MINUSMINUS) && !slot->ptrVal))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Pointer is null");

    if (typeReal(type))
    {
        switch (op)
        {
            case TOK_PLUS:  break;
            case TOK_MINUS: slot->realVal = -slot->realVal; break;
            
            default:        error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else if (type->kind == TYPE_UINT)
    {
        switch (op)
        {
            case TOK_PLUS:       break;
            case TOK_MINUS:      slot->intVal  = -slot->uintVal; break;
            case TOK_XOR:        slot->uintVal = ~slot->uintVal; break;

            case TOK_PLUSPLUS:   (*(uint64_t *)slot->ptrVal)++; fiber->top++; break;
            case TOK_MINUSMINUS: (*(uint64_t *)slot->ptrVal)--; fiber->top++; break;

            default:             error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else
    {
        switch (op)
        {
            case TOK_PLUS:       break;
            case TOK_MINUS:      slot->uintVal = -slot->uintVal; break;
            case TOK_NOT:        slot->intVal = !slot->intVal; break;
            case TOK_XOR:        slot->intVal = ~slot->intVal; break;

            // Signed integers wrap around, as unsigned ones do
            case TOK_PLUSPLUS:
            {
                switch (type->kind)
                {
                    case TYPE_INT8:
                    case TYPE_UINT8:  (*(uint8_t  *)slot->ptrVal)++; break;
                    case TYPE_INT16:
                    case TYPE_UINT16: (*(uint16_t *)slot->ptrVal)++; break;
                    case TYPE_INT32:
                    case TYPE_UINT32: (*(uint32_t *)slot->ptrVal)++; break;
                    case TYPE_INT:    (*(uint64_t *)slot->ptrVal)++; break;
                    
                    default:          error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;
                }
                fiber->top++;
                break;
            }

            case TOK_MINUSMINUS:
            {
                switch (type->kind)
                {
                    case TYPE_INT8:
                    case TYPE_UINT8:  (*(uint8_t  *)slot->ptrVal)--; break;
                    case TYPE_INT16:
                    case TYPE_UINT16: (*(uint16_t *)slot->ptrVal)--; break;
                    case TYPE_INT32:
                    case TYPE_UINT32: (*(uint32_t *)slot->ptrVal)--; break;
                    case TYPE_INT:    (*(uint64_t *)slot->ptrVal)--; break;
                    
                    default:          error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal type"); return;
                }
                fiber->top++;
                break;
            }

            default: error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    fiber->ip++;
}


static FORCE_INLINE void doBinary(Fiber *fiber, HeapPages *pages, Error *error)
{
    const TokenKind op = fiber->code[fiber->ip].tokKind;
    const Type *type = fiber->code[fiber->ip].type;
    
    const Slot rhs = *fiber->top++;
    Slot *lhs = fiber->top;

    if (type->kind == TYPE_PTR)
    {
        switch (op)
        {
            case TOK_EQEQ:      lhs->intVal = lhs->ptrVal == rhs.ptrVal; break;
            case TOK_NOTEQ:     lhs->intVal = lhs->ptrVal != rhs.ptrVal; break;
            case TOK_GREATER:   lhs->intVal = lhs->ptrVal >  rhs.ptrVal; break;
            case TOK_LESS:      lhs->intVal = lhs->ptrVal <  rhs.ptrVal; break;
            case TOK_GREATEREQ: lhs->intVal = lhs->ptrVal >= rhs.ptrVal; break;
            case TOK_LESSEQ:    lhs->intVal = lhs->ptrVal <= rhs.ptrVal; break;            
            
            default:            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else if (type->kind == TYPE_STR)
    {
        char *lhsStr = (char *)lhs->ptrVal;
        if (!lhsStr)
            lhsStr = doGetEmptyStr();

        char *rhsStr = (char *)rhs.ptrVal;
        if (!rhsStr)
            rhsStr = doGetEmptyStr();

        doCheckStr(lhsStr, error);
        doCheckStr(rhsStr, error);

        switch (op)
        {
            case TOK_PLUS:
            case TOK_PLUSEQ:
            {
                const int lhsLen = getStrDims(lhsStr)->len;
                const int rhsLen = getStrDims(rhsStr)->len;

                const bool inPlace = op == TOK_PLUSEQ && getStrDims(lhsStr)->capacity >= lhsLen + rhsLen + 1;

                char *buf = NULL;
                if (inPlace)
                {
                    buf = lhsStr;
                }
                else
                {
                    buf = doAllocStr(pages, lhsLen + rhsLen, error);
                    memmove(buf, lhsStr, lhsLen);
                }

                memmove(buf + lhsLen, rhsStr, rhsLen + 1);
                getStrDims(buf)->len = lhsLen + rhsLen;

                lhs->ptrVal = buf;
                break;
            }

            case TOK_EQEQ:      lhs->intVal = strcmp(lhsStr, rhsStr) == 0; break;
            case TOK_NOTEQ:     lhs->intVal = strcmp(lhsStr, rhsStr) != 0; break;
            case TOK_GREATER:   lhs->intVal = strcmp(lhsStr, rhsStr)  > 0; break;
            case TOK_LESS:      lhs->intVal = strcmp(lhsStr, rhsStr)  < 0; break;
            case TOK_GREATEREQ: lhs->intVal = strcmp(lhsStr, rhsStr) >= 0; break;
            case TOK_LESSEQ:    lhs->intVal = strcmp(lhsStr, rhsStr) <= 0; break;
            
            default:            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else if (type->kind == TYPE_ARRAY || type->kind == TYPE_DYNARRAY || type->kind == TYPE_STRUCT)
    {
        switch (op)
        {
            case TOK_EQEQ:      lhs->intVal = doCompare(*lhs, rhs, type, error) == 0; break;
            case TOK_NOTEQ:     lhs->intVal = doCompare(*lhs, rhs, type, error) != 0; break;
            case TOK_GREATER:   lhs->intVal = doCompare(*lhs, rhs, type, error)  > 0; break;
            case TOK_LESS:      lhs->intVal = doCompare(*lhs, rhs, type, error)  < 0; break;
            case TOK_GREATEREQ: lhs->intVal = doCompare(*lhs, rhs, type, error) >= 0; break;
            case TOK_LESSEQ:    lhs->intVal = doCompare(*lhs, rhs, type, error) <= 0; break;            
            
            default:            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else if (typeReal(type))
    {
        switch (op)
        {
            case TOK_PLUS:  lhs->realVal += rhs.realVal; break;
            case TOK_MINUS: lhs->realVal -= rhs.realVal; break;
            case TOK_MUL:   lhs->realVal *= rhs.realVal; break;
            case TOK_DIV:
            {
                if (UNLIKELY(rhs.realVal == 0))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Division by zero");
                lhs->realVal /= rhs.realVal;
                break;
            }
            case TOK_MOD:
            {
                if (UNLIKELY(rhs.realVal == 0))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Division by zero");
                lhs->realVal = fmod(lhs->realVal, rhs.realVal);
                break;
            }

            case TOK_EQEQ:      lhs->intVal = lhs->realVal == rhs.realVal; break;
            case TOK_NOTEQ:     lhs->intVal = lhs->realVal != rhs.realVal; break;
            case TOK_GREATER:   lhs->intVal = lhs->realVal >  rhs.realVal; break;
            case TOK_LESS:      lhs->intVal = lhs->realVal <  rhs.realVal; break;
            case TOK_GREATEREQ: lhs->intVal = lhs->realVal >= rhs.realVal; break;
            case TOK_LESSEQ:    lhs->intVal = lhs->realVal <= rhs.realVal; break;
            
            default:            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else if (type->kind == TYPE_UINT)
    {
        switch (op)
        {
            case TOK_PLUS:  lhs->uintVal += rhs.uintVal; break;
            case TOK_MINUS: lhs->uintVal -= rhs.uintVal; break;
            case TOK_MUL:   lhs->uintVal *= rhs.uintVal; break;
            case TOK_DIV:
            {
                if (UNLIKELY(rhs.uintVal == 0))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Division by zero");
                lhs->uintVal /= rhs.uintVal;
                break;
            }
            case TOK_MOD:
            {
                if (UNLIKELY(rhs.uintVal == 0))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Division by zero");
                lhs->uintVal %= rhs.uintVal;
                break;
            }

            case TOK_SHL:   lhs->uintVal <<= rhs.uintVal & 63; break;
            case TOK_SHR:   lhs->uintVal >>= rhs.uintVal & 63; break;
            case TOK_AND:   lhs->uintVal &= rhs.uintVal; break;
            case TOK_OR:    lhs->uintVal |= rhs.uintVal; break;
            case TOK_XOR:   lhs->uintVal ^= rhs.uintVal; break;

            case TOK_EQEQ:      lhs->intVal = lhs->uintVal == rhs.uintVal; break;
            case TOK_NOTEQ:     lhs->intVal = lhs->uintVal != rhs.uintVal; break;
            case TOK_GREATER:   lhs->intVal = lhs->uintVal >  rhs.uintVal; break;
            case TOK_LESS:      lhs->intVal = lhs->uintVal <  rhs.uintVal; break;
            case TOK_GREATEREQ: lhs->intVal = lhs->uintVal >= rhs.uintVal; break;
            case TOK_LESSEQ:    lhs->intVal = lhs->uintVal <= rhs.uintVal; break;

            default:            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }
    else  // All ordinal types except TYPE_UINT
    {
        switch (op)
        {
            // Signed integers wrap around, as unsigned ones do
            case TOK_PLUS:  lhs->uintVal += rhs.uintVal; break;
            case TOK_MINUS: lhs->uintVal -= rhs.uintVal; break;
            case TOK_MUL:   lhs->uintVal *= rhs.uintVal; break;
            case TOK_DIV:
            {
                if (UNLIKELY(rhs.intVal == 0))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Division by zero");
                if (UNLIKELY(lhs->intVal == LLONG_MIN && rhs.intVal == -1))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Overflow of int");
                lhs->intVal /= rhs.intVal;
                break;
            }
            case TOK_MOD:
            {
                if (UNLIKELY(rhs.intVal == 0))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Division by zero");
                if (UNLIKELY(lhs->intVal == LLONG_MIN && rhs.intVal == -1))
                    error->runtimeHandler(error->context, ERR_RUNTIME, "Overflow of int");
                lhs->intVal %= rhs.intVal;
                break;
            }

            case TOK_SHL:   lhs->uintVal <<= rhs.intVal & 63; break;
            case TOK_SHR:   lhs->intVal  >>= rhs.intVal & 63; break;
            case TOK_AND:   lhs->intVal &= rhs.intVal; break;
            case TOK_OR:    lhs->intVal |= rhs.intVal; break;
            case TOK_XOR:   lhs->intVal ^= rhs.intVal; break;

            case TOK_EQEQ:      lhs->intVal = lhs->intVal == rhs.intVal; break;
            case TOK_NOTEQ:     lhs->intVal = lhs->intVal != rhs.intVal; break;
            case TOK_GREATER:   lhs->intVal = lhs->intVal >  rhs.intVal; break;
            case TOK_LESS:      lhs->intVal = lhs->intVal <  rhs.intVal; break;
            case TOK_GREATEREQ: lhs->intVal = lhs->intVal >= rhs.intVal; break;
            case TOK_LESSEQ:    lhs->intVal = lhs->intVal <= rhs.intVal; break;

            default:            error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        }
    }

    fiber->ip++;
}


static FORCE_INLINE void doGetArrayPtr(Fiber *fiber, bool dereference, Error *error)
{
    const int64_t itemSize = fiber->code[fiber->ip].operand.int32Val[0];
    int64_t len = fiber->code[fiber->ip].operand.int32Val[1];
    const int64_t index = (fiber->top++)->intVal;

    char *data = fiber->top->ptrVal;

    if (len >= 0)   // For arrays, nonnegative length must be explicitly provided
    {
        if (UNLIKELY(!data))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Array is null");
    }
    else            // For strings, negative length means that the actual string length is to be used
    {
        if (!data)
            data = doGetEmptyStr();
        doCheckStr(data, error);
        len = getStrDims(data)->len;
    }

    if (UNLIKELY(index < 0 || index > len - 1))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Index %lld is out of range 0...%lld", index, len - 1);

    fiber->top->ptrVal = data + itemSize * index;

    if (dereference)
        doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);

    fiber->ip++;
}


static FORCE_INLINE void doGetDynArrayPtr(Fiber *fiber, bool dereference, Error *error)
{
    const int64_t index = (fiber->top++)->intVal;
    const DynArray *array = (fiber->top++)->ptrVal;

    if (UNLIKELY(!array || !array->data))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Dynamic array is null");

    const int64_t itemSize = array->itemSize;
    const int64_t len = getDims(array)->len;

    if (UNLIKELY(index < 0 || index > len - 1))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Index %lld is out of range 0...%lld", index, len - 1);

    (--fiber->top)->ptrVal = (char *)array->data + itemSize * index;

    if (dereference)
        doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);

    fiber->ip++;
}


static FORCE_INLINE void doGetMapPtr(Fiber *fiber, HeapPages *pages, bool dereference, Error *error)
{
    const Slot key = *fiber->top++;
    Map *map = (fiber->top++)->ptrVal;
    const Type *mapType = fiber->code[fiber->ip].type;

    (--fiber->top)->ptrVal = doGetMapNodeData(map, key, mapType, fiber, pages, error);

    if (dereference)
        doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);    

    fiber->ip++;
}


static FORCE_INLINE void doGetFieldPtr(Fiber *fiber, bool dereference, Error *error)
{
    const int64_t fieldOffset = fiber->code[fiber->ip].operand.intVal;

    if (UNLIKELY(!fiber->top->ptrVal))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Array or structure is null");

    fiber->top->ptrVal = (char *)fiber->top->ptrVal + fieldOffset;

    if (dereference)
        doDerefImpl(fiber->top, fiber->code[fiber->ip].typeKind, error);

    fiber->ip++;
}


static FORCE_INLINE void doAssertType(Fiber *fiber)
{
    const Interface *interface = (fiber->top++)->ptrVal;
    const Type *type = fiber->code[fiber->ip].type;

    (--fiber->top)->ptrVal = (interface->selfType && typeEquivalent(type, interface->selfType)) ? interface->self : NULL;
    fiber->ip++;
}


static FORCE_INLINE void doAssertRange(Fiber *fiber, Error *error)
{
    const TypeKind destTypeKind = fiber->code[fiber->ip].typeKind;
    const Type *srcType = fiber->code[fiber->ip].type;

    Const arg;
    if (typeKindReal(destTypeKind))
        arg.realVal = fiber->top->realVal;
    else
        arg.intVal = fiber->top->intVal;

    if (UNLIKELY(typeConvOverflow(destTypeKind, srcType->kind, arg)))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Overflow of %s", typeKindSpelling(destTypeKind));

    fiber->ip++;
}


static FORCE_INLINE void doGoto(Fiber *fiber)
{
    fiber->ip = fiber->code[fiber->ip].operand.intVal;
}


static FORCE_INLINE void doGotoIf(Fiber *fiber)
{
    if ((fiber->top++)->intVal)
        fiber->ip = fiber->code[fiber->ip].operand.intVal;
    else
        fiber->ip++;
}


static FORCE_INLINE void doGotoIfNot(Fiber *fiber)
{
    if (!(fiber->top++)->intVal)
        fiber->ip = fiber->code[fiber->ip].operand.intVal;
    else
        fiber->ip++;
}


static FORCE_INLINE void doCall(Fiber *fiber, Error *error)
{
    // For direct calls, entry point address is stored in the instruction
    const int entryOffset = fiber->code[fiber->ip].operand.intVal;

    // Push return address and go to the entry point
    (--fiber->top)->intVal = fiber->ip + 1;
    fiber->ip = entryOffset;
}


static FORCE_INLINE void doCallIndirect(Fiber *fiber, Error *error)
{
    // For indirect calls, entry point address is below the parameters on the stack
    const int64_t paramSlots = fiber->code[fiber->ip].operand.intVal;
    const int64_t entryOffset = (fiber->top + paramSlots)->intVal;

    if (UNLIKELY(entryOffset == 0))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Called function is not defined");

    // Push return address and go to the entry point
    (--fiber->top)->intVal = fiber->ip + 1;
    fiber->ip = entryOffset;
}


static FORCE_INLINE void doCallExtern(Fiber *fiber, Error *error)
{
    const UmkaExternFunc fn = (UmkaExternFunc)fiber->code[fiber->ip].operand.ptrVal;

    fiber->reg[REG_RESULT].ptrVal = error->context;    // Upon entry, the result slot stores the Umka instance

    const int ip = fiber->ip;
    fn(&stackGetFrameParams(fiber->base)->apiSlot, &fiber->reg[REG_RESULT].apiSlot);
    fiber->ip = ip;

    fiber->ip++;
}


static FORCE_INLINE int64_t doRealToInt(double val, Error *error)
{
    if (UNLIKELY(typeConvOverflow(TYPE_INT, TYPE_REAL, (Const){.realVal = val})))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Overflow of int");
    return (int64_t)val;
}


static FORCE_INLINE void doCallBuiltin(Fiber *fiber, Fiber **newFiber, HeapPages *pages, Error *error)
{
    // Preserve instruction pointer, in case any of the standard calls end up calling Umka again
    const int ip = fiber->ip;

    const BuiltinFunc builtin = fiber->code[fiber->ip].operand.builtinVal;
    const TypeKind typeKind   = fiber->code[fiber->ip].typeKind;

    switch (builtin)
    {
        // I/O
        case BUILTIN_PRINTF:        doBuiltinPrintf(fiber, pages, true,  false, error); break;
        case BUILTIN_FPRINTF:       doBuiltinPrintf(fiber, pages, false, false, error); break;
        case BUILTIN_SPRINTF:       doBuiltinPrintf(fiber, pages, false, true,  error); break;
        case BUILTIN_SCANF:         doBuiltinScanf (fiber, pages, true,  false, error); break;
        case BUILTIN_FSCANF:        doBuiltinScanf (fiber, pages, false, false, error); break;
        case BUILTIN_SSCANF:        doBuiltinScanf (fiber, pages, false, true,  error); break;

        // Math
        case BUILTIN_MAKEREAL:
        case BUILTIN_MAKEREALLEFT:
        {
            const int depth = (builtin == BUILTIN_MAKEREALLEFT) ? 1 : 0;
            if (typeKind == TYPE_UINT)
                (fiber->top + depth)->realVal = (fiber->top + depth)->uintVal;
            else
                (fiber->top + depth)->realVal = (fiber->top + depth)->intVal;
            break;
        }
        case BUILTIN_ROUND:         fiber->top->intVal = doRealToInt(round(fiber->top->realVal), error); break;
        case BUILTIN_TRUNC:         fiber->top->intVal = doRealToInt(trunc(fiber->top->realVal), error); break;
        case BUILTIN_CEIL:          fiber->top->intVal = doRealToInt(ceil (fiber->top->realVal), error); break;
        case BUILTIN_FLOOR:         fiber->top->intVal = doRealToInt(floor(fiber->top->realVal), error); break;
        case BUILTIN_ABS:
        {
            if (UNLIKELY(fiber->top->intVal == LLONG_MIN))
                error->runtimeHandler(error->context, ERR_RUNTIME, "abs() domain error");
            fiber->top->intVal = llabs(fiber->top->intVal);
            break;
        }
        case BUILTIN_FABS:          fiber->top->realVal = fabs(fiber->top->realVal); break;
        case BUILTIN_SQRT:
        {
            if (UNLIKELY(fiber->top->realVal < 0))
                error->runtimeHandler(error->context, ERR_RUNTIME, "sqrt() domain error");
            fiber->top->realVal = sqrt(fiber->top->realVal);
            break;
        }
        case BUILTIN_SIN:           fiber->top->realVal = sin (fiber->top->realVal); break;
        case BUILTIN_COS:           fiber->top->realVal = cos (fiber->top->realVal); break;
        case BUILTIN_ATAN:          fiber->top->realVal = atan(fiber->top->realVal); break;
        case BUILTIN_ATAN2:
        {
            double x = (fiber->top++)->realVal;
            double y = fiber->top->realVal;
            if (UNLIKELY(x == 0 && y == 0))
                error->runtimeHandler(error->context, ERR_RUNTIME, "atan2() domain error");
            fiber->top->realVal = atan2(y, x);
            break;
        }
        case BUILTIN_EXP:           fiber->top->realVal = exp (fiber->top->realVal); break;
        case BUILTIN_LOG:
        {
            if (UNLIKELY(fiber->top->realVal <= 0))
                error->runtimeHandler(error->context, ERR_RUNTIME, "log() domain error");
            fiber->top->realVal = log(fiber->top->realVal);
            break;
        }

        // Memory
        case BUILTIN_NEW:           doBuiltinNew(fiber, pages, error); break;
        case BUILTIN_MAKE:          doBuiltinMake(fiber, pages, error); break;
        case BUILTIN_MAKEFROMARR:   doBuiltinMakeFromArr(fiber, pages, error); break;
        case BUILTIN_MAKEFROMSTR:   doBuiltinMakeFromStr(fiber, pages, error); break;
        case BUILTIN_MAKEARR:       doBuiltinMakeArr(fiber, error); break;
        case BUILTIN_MAKESTR:       doBuiltinMakeStr(fiber, pages, error); break;
        case BUILTIN_COPY:          doBuiltinCopy(fiber, pages, error); break;
        case BUILTIN_APPEND:        doBuiltinAppend(fiber, pages, error); break;
        case BUILTIN_INSERT:        doBuiltinInsert(fiber, pages, error); break;
        case BUILTIN_DELETE:        doBuiltinDelete(fiber, error); break;
        case BUILTIN_SLICE:         doBuiltinSlice(fiber, pages, error); break;
        case BUILTIN_SORT:          doBuiltinSort(fiber, error); break;
        case BUILTIN_SORTFAST:      doBuiltinSortFast(fiber, error); break;
        case BUILTIN_LEN:           doBuiltinLen(fiber, error); break;
        case BUILTIN_CAP:           doBuiltinCap(fiber, error); break;
        case BUILTIN_SIZEOF:        error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;       // Done at compile time
        case BUILTIN_VALID:         doBuiltinValid(fiber, error); break;

        // Maps
        case BUILTIN_VALIDKEY:      doBuiltinValidKey(fiber, error); break;
        case BUILTIN_KEYS:          doBuiltinKeys(fiber, pages, error); break;
        case BUILTIN_KEYSVALS:      doBuiltinKeysVals(fiber, pages, error); break;

        // Fibers
        case BUILTIN_RESUME:        doBuiltinResume(fiber, newFiber, error); break;

        // Misc
        case BUILTIN_GC:            doBuiltinGc(fiber);                    break;
        case BUILTIN_MEMUSAGE:      doBuiltinMemUsage(fiber, pages);       break;
        case BUILTIN_EXIT:          doBuiltinExit(fiber, error); return;
    }

    fiber->ip = ip;
    fiber->ip++;
}


static FORCE_INLINE void doReturn(Fiber *fiber, Fiber **newFiber)
{
    // Pop return address
    const int returnOffset = (fiber->top++)->intVal;

    if (returnOffset == RETURN_FROM_FIBER)
    {
        // For fiber function, kill the fiber, extract the parent fiber pointer and switch to it
        fiber->alive = false;
        *newFiber = fiber->parent;
    }
    else
    {
        // For conventional function, remove parameters from the stack and go back
        fiber->top += fiber->code[fiber->ip].operand.intVal;
        fiber->ip = returnOffset;
    }
}


static FORCE_INLINE void doEnterFrame(Fiber *fiber, const UmkaHookFunc *hooks, Error *error)
{
    const StackFrameLayout *layout = fiber->code[fiber->ip].operand.ptrVal;
    const int64_t localVarSlots = layout->localVarSlots;

    // Allocate stack frame
    if (UNLIKELY(fiber->top - localVarSlots - fiber->stack < MEM_MIN_FREE_STACK))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Stack overflow");

    // Push old stack frame base pointer, set new one
    (--fiber->top)->ptrVal = fiber->base;
    fiber->base = fiber->top;

    // Push reserved slot
    (--fiber->top)->intVal = 0;

    // Push stack frame layout table pointer
    (--fiber->top)->ptrVal = (StackFrameLayout *)layout;

    // Move stack top
    fiber->top -= localVarSlots;

    // Zero the whole stack frame
    memset(fiber->top, 0, localVarSlots * sizeof(Slot));

    // Call 'call' hook, if any
    doHook(fiber, hooks, UMKA_HOOK_CALL);

    fiber->ip++;
}


static FORCE_INLINE void doLeaveFrame(Fiber *fiber, const UmkaHookFunc *hooks, Error *error)
{
    const StackFrameLayout *layout = stackGetFrameLayout(fiber->base);
    const Type *resultType = layout->resultType;
    const Slot result = fiber->reg[REG_RESULT];

    if (UNLIKELY(resultType->kind == TYPE_PTR && result.ptrVal >= (void *)fiber->top && result.ptrVal < (void *)(stackGetFrameParams(fiber->base) + layout->numParamSlots)))
        error->runtimeHandler(error->context, ERR_RUNTIME, "Pointer to a local variable escapes from the function");

    // Stale registers would keep garbage alive (the result register is stale as well if the result is structured)
    memset(fiber->reg, 0, sizeof(fiber->reg));
    if (resultType->kind != TYPE_VOID && layout->numResultParams == 0)
        fiber->reg[REG_RESULT] = result;

    // Call 'return' hook, if any
    doHook(fiber, hooks, UMKA_HOOK_RETURN);

    // Restore stack top
    fiber->top = fiber->base;

    // Pop old stack frame base pointer
    fiber->base = (Slot *)(fiber->top++)->ptrVal;

    fiber->ip++;
}


static FORCE_INLINE void doHalt(VM *vm)
{
    vm->fiber->alive = false;
}


static void vmLoop(VM *vm)
{
    if (UNLIKELY(vm->callNesting++ >= MAX_VM_CALL_NESTING))
        vm->error->runtimeHandler(vm->error->context, ERR_RUNTIME, "Interpreter call nesting is too deep");
    
    Fiber *fiber = vm->fiber;
    HeapPages *pages = &vm->pages;
    const UmkaHookFunc *hooks = vm->hooks;
    Error *error = vm->error;

    while (1)
    {
        if (UNLIKELY(fiber->top - fiber->stack < MEM_MIN_FREE_STACK))
            error->runtimeHandler(error->context, ERR_RUNTIME, "Stack overflow");

        if (UNLIKELY(pages->gcRequested))
            vmCollectGarbage(vm);

        switch (fiber->code[fiber->ip].opcode)
        {
            case OP_PUSH:                           doPush(fiber, error);                         break;
            case OP_PUSH_GLOBAL:                    doPushGlobal(fiber, error);                   break;
            case OP_PUSH_ZERO:                      doPushZero(fiber, error);                     break;
            case OP_PUSH_LOCAL_PTR:                 doPushLocalPtr(fiber);                        break;
            case OP_PUSH_LOCAL_PTR_ZERO:            doPushLocalPtrZero(fiber);                    break;
            case OP_PUSH_LOCAL:                     doPushLocal(fiber, error);                    break;
            case OP_PUSH_REG:                       doPushReg(fiber);                             break;
            case OP_PUSH_UPVALUE:                   doPushUpvalue(fiber, error);                  break;
            case OP_POP:                            doPop(fiber);                                 break;
            case OP_POP_REG:                        doPopReg(fiber);                              break;
            case OP_POP_LOCAL:                      doPopLocal(fiber, error);                     break;
            case OP_DUP:                            doDup(fiber);                                 break;
            case OP_SWAP:                           doSwap(fiber);                                break;
            case OP_ZERO:                           doZero(fiber);                                break;
            case OP_DEREF:                          doDeref(fiber, error);                        break;
            case OP_ASSIGN:                         doAssign(fiber, false, error);                break;
            case OP_SWAP_ASSIGN:                    doAssign(fiber, true, error);                 break;
            case OP_ASSIGN_PARAM:                   doAssignParam(fiber, error);                  break;
            case OP_UNARY:                          doUnary(fiber, error);                        break;
            case OP_BINARY:                         doBinary(fiber, pages, error);                break;
            case OP_GET_ARRAY_PTR:                  doGetArrayPtr(fiber, false, error);           break;
            case OP_GET_ARRAY:                      doGetArrayPtr(fiber, true, error);            break;
            case OP_GET_DYNARRAY_PTR:               doGetDynArrayPtr(fiber, false, error);        break;
            case OP_GET_DYNARRAY:                   doGetDynArrayPtr(fiber, true, error);         break;
            case OP_GET_MAP_PTR:                    doGetMapPtr(fiber, pages, false, error);      break;
            case OP_GET_MAP:                        doGetMapPtr(fiber, pages, true, error);       break;
            case OP_GET_FIELD_PTR:                  doGetFieldPtr(fiber, false, error);           break;
            case OP_GET_FIELD:                      doGetFieldPtr(fiber, true, error);            break;
            case OP_ASSERT_TYPE:                    doAssertType(fiber);                          break;
            case OP_ASSERT_RANGE:                   doAssertRange(fiber, error);                  break;
            case OP_GOTO:                           doGoto(fiber);                                break;
            case OP_GOTO_IF:                        doGotoIf(fiber);                              break;
            case OP_GOTO_IF_NOT:                    doGotoIfNot(fiber);                           break;
            case OP_CALL:                           doCall(fiber, error);                         break;
            case OP_CALL_INDIRECT:                  doCallIndirect(fiber, error);                 break;
            case OP_CALL_EXTERN:                    doCallExtern(fiber, error);                   break;
            case OP_CALL_BUILTIN:
            {
                Fiber *newFiber = NULL;
                doCallBuiltin(fiber, &newFiber, pages, error);

                if (!fiber->alive)
                    goto end;

                if (newFiber && newFiber != fiber)
                {
                    fiber = vm->fiber = newFiber;
                    doHook(fiber, hooks, UMKA_HOOK_RESUME);
                }

                break;
            }
            case OP_RETURN:
            {
                Fiber *newFiber = NULL;
                doReturn(fiber, &newFiber);

                if (newFiber)
                {
                    fiber = vm->fiber = newFiber;
                    doHook(fiber, hooks, UMKA_HOOK_RESUME);
                }

                if (!fiber->alive || fiber->ip == RETURN_FROM_VM)
                    goto end;

                break;
            }
            case OP_ENTER_FRAME:                    doEnterFrame(fiber, hooks, error);            break;
            case OP_LEAVE_FRAME:                    doLeaveFrame(fiber, hooks, error);            break;
            case OP_HALT:                           doHalt(vm);                                   goto end;

            default: error->runtimeHandler(error->context, ERR_RUNTIME, "Illegal instruction"); return;
        } // switch
    }

    end: 
    vm->callNesting--;
}


void vmCall(VM *vm, UmkaFuncContext *fn)
{
    if (UNLIKELY(!vm->fiber->alive))
        vm->error->runtimeHandler(vm->error->context, ERR_RUNTIME, "Cannot run a dead fiber");

    if (UNLIKELY(!fn || fn->entryOffset <= 0))
        vm->error->runtimeHandler(vm->error->context, ERR_RUNTIME, "Called function is not defined");

    // Push parameters
    int numParamSlots = 0;
    bool hasStructuredResult = false;
    if (fn->params)
    {
        const StackFrameLayout *layout = *vmGetStackFrameLayout(fn->params);
        numParamSlots = layout->numParamSlots;

        if (layout->numResultParams > 0)
        {
            if (UNLIKELY(!fn->result || !fn->result->ptrVal))
                vm->error->runtimeHandler(vm->error->context, ERR_RUNTIME, "Storage for structured result is not specified");
            fn->params[layout->param[layout->numParams - 1].firstSlotIndex].ptrVal = fn->result->ptrVal;
            hasStructuredResult = true;
        }
    }
    else
        numParamSlots = sizeof(Interface) / sizeof(Slot);    // Only upvalue

    vm->fiber->top -= numParamSlots;

    UmkaStackSlot empty = {0};
    for (int i = 0; i < numParamSlots; i++)
        vm->fiber->top[i].apiSlot = fn->params ? fn->params[i] : empty;

    // Push 'return from VM' signal as return address
    (--vm->fiber->top)->intVal = RETURN_FROM_VM;

    // Go to the entry point
    vm->fiber->ip = fn->entryOffset;

    // Main loop
    vmLoop(vm);

    // Save result, unless it is structured and has already been copied to fn->result->ptrVal
    if (fn->result && !hasStructuredResult)
        *(fn->result) = vm->fiber->reg[REG_RESULT].apiSlot;
}


bool vmAlive(VM *vm)
{
    return vm->mainFiber->alive;
}


void vmKill(VM *vm)
{
    vm->mainFiber->alive = false;
}


int vmAsm(int ip, const Instruction *code, const DebugInfo *debugPerInstr, const Idents *idents, char *buf, int size)
{
    const Instruction *instr = &code[ip];
    const DebugInfo *debug = &debugPerInstr[ip];

    char opcodeBuf[DEFAULT_STR_LEN + 1];
    snprintf(opcodeBuf, DEFAULT_STR_LEN + 1, "%s", opcodeSpelling[instr->opcode]);
    int chars = snprintf(buf, size, "%09d %6d %28s", ip, debug->line, opcodeBuf);

    if (instr->tokKind != TOK_NONE)
        chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", lexSpelling(instr->tokKind));

    if (instr->type)
    {
        char typeBuf[DEFAULT_STR_LEN + 1];
        chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", typeSpelling(NULL, instr->type, typeBuf));
    }

    if (instr->typeKind != TYPE_NONE && (!instr->type || instr->opcode == OP_ASSERT_RANGE || instr->opcode == OP_GET_MAP))
        chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", typeKindSpelling(instr->typeKind));

    char varBuf[DEFAULT_STR_LEN + 1];
    
    switch (instr->opcode)
    {
        case OP_PUSH:
        {
            if (instr->typeKind == TYPE_PTR)
                chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", identSpellingByPtr(idents, instr->operand.ptrVal, varBuf));
            else if (instr->typeKind == TYPE_REAL)
                chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %lg", instr->operand.realVal);
            else if (instr->typeKind == TYPE_FN)
                chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s (%lld)", debugPerInstr[instr->operand.intVal].fnName, (long long int)instr->operand.intVal);
            else
                chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %lld", (long long int)instr->operand.intVal);
            break;
        }
        case OP_PUSH_REG:
        case OP_POP_REG:
        {
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", regSpelling[instr->operand.intVal]); 
            break;
        }
        case OP_PUSH_ZERO:
        case OP_PUSH_LOCAL_PTR:
        case OP_PUSH_LOCAL:
        case OP_POP:
        case OP_POP_LOCAL:
        case OP_ZERO:
        case OP_ASSIGN_PARAM:
        case OP_GET_FIELD_PTR:
        case OP_GET_FIELD:
        case OP_GOTO:
        case OP_GOTO_IF:
        case OP_GOTO_IF_NOT:
        case OP_CALL_INDIRECT:
        case OP_RETURN:                 
        {
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %lld", (long long int)instr->operand.intVal); 
            break;
        }
        case OP_CALL:
        {
            const char *fnName = debugPerInstr[instr->operand.intVal].fnName;
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s (%lld)", fnName, (long long int)instr->operand.intVal);
            break;
        }
        case OP_PUSH_LOCAL_PTR_ZERO:
        case OP_GET_ARRAY_PTR:
        case OP_GET_ARRAY:              
        {
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %d %d", (int)instr->operand.int32Val[0], (int)instr->operand.int32Val[1]); 
            break;
        }
        case OP_PUSH_GLOBAL:       
        {
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", identSpellingByPtr(idents, instr->operand.ptrVal, varBuf)); 
            break;
        }
        case OP_ENTER_FRAME:
        case OP_CALL_EXTERN:            
        {
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %p",instr->operand.ptrVal); 
            break;
        }
        case OP_CALL_BUILTIN:
        {
            chars += snprintf(nonnull(buf, chars), sizeLeft(buf, size, chars), " %s", builtinSpelling[instr->operand.builtinVal]); 
            break;
        }
        default: 
            break;
    }

    return chars;
}


bool vmUnwindCallStack(VM *vm, const Slot **base, int *ip)
{
    return stackUnwind(vm->fiber, base, ip);
}


void vmSetHook(VM *vm, UmkaHookEvent event, UmkaHookFunc hook)
{
    vm->hooks[event] = hook;
}


void *vmAllocData(VM *vm, int size, UmkaExternFunc onFree)
{
    return chunkAlloc(&vm->pages, size, NULL, onFree, vm->error);
}


void vmIncRef(VM *vm, void *ptr)
{
    HeapPage *page = pageFind(&vm->pages, ptr);
    if (!page)
        return;

    void *data = pageGetChunk(page, ptr)->data;

    *(GCCandidate *)flexArrayPush((AnyFlexArray *)&vm->pages.hostRoots) = (GCCandidate){.ptr = data, .type = NULL};
}


void vmDecRef(VM *vm, void *ptr)
{
    HeapPage *page = pageFind(&vm->pages, ptr);
    if (!page)
        return;

    void *data = pageGetChunk(page, ptr)->data;

    for (int i = vm->pages.hostRoots.len - 1; i >= 0; i--)
    {
        if (vm->pages.hostRoots.data[i].ptr == data)
        {
            flexArrayDelete((AnyFlexArray *)&vm->pages.hostRoots, i);
            return;
        }
    }
}


void *vmGetMapNodeData(VM *vm, Map *map, void *key)
{
    if (!map || !map->type || !key)
        return NULL;

    Slot keySlot = {.ptrVal = key};
    doDerefImpl(&keySlot, typeMapKey(map->type)->kind, vm->error);

    return doGetMapNodeData(map, keySlot, map->type, vm->fiber, &vm->pages, vm->error);
}


void vmGetMapKeys(VM *vm, Map *map, const Type *keysType, DynArray *keys)
{
    doAllocDynArray(&vm->pages, keys, keysType, (map && map->root) ? map->root->len : 0, false, vm->error);

    if (map && map->root)
        doGetMapKeys(map, keys->data, vm->error);
}


char *vmMakeStr(VM *vm, const char *str)
{
    if (!str)
        return NULL;

    char *buf = doAllocStr(&vm->pages, strlen(str), vm->error);
    strcpy(buf, str);
    return buf;
}


void vmMakeDynArray(VM *vm, DynArray *array, const Type *type, int len)
{
    if (!array)
        return;

    doAllocDynArray(&vm->pages, array, type, len, true, vm->error);
}


DynArray *vmMakeConstDynArray(VM *vm, const Type *type, int64_t len)
{
    DynArray *array = storageAdd(vm->storage, sizeof(DynArray));

    doAllocDynArray(&vm->pages, array, type, len, false, vm->error);
    vmIncRef(vm, array->data);

    return array;
}


void *vmMakeStruct(VM *vm, const Type *type)
{
    return chunkAlloc(&vm->pages, type->size, type, NULL, vm->error);
}


int64_t vmGetMemUsage(VM *vm)
{
    return vm->pages.occupiedSize;
}


const char *vmBuiltinSpelling(BuiltinFunc builtin)
{
    return builtinSpelling[builtin];
}

