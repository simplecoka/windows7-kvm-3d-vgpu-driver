#pragma once

// C++11 nullptr -> NULL（VS 2008 / MSVC 15.0 不支持 nullptr）
#ifndef nullptr
#define nullptr NULL
#endif

// WDK 10 SAL 宏 -> 空（静态分析专用）
#ifndef _In_
#define _In_
#define _In_opt_
#define _In_reads_bytes_(x)
#define _In_reads_(x)
#define _Inout_
#define _Inout_opt_
#define _Out_
#define _Out_opt_
#define _Out_writes_bytes_(x)
#define _Out_writes_(x)
#define _Outptr_result_bytebuffer_(x)
#define _When_(cond, ann)
#define _In_reads_opt_z_(x)
#define _Outptr_opt_
#define _Outptr_
#define _Field_size_(x)
#define _IRQL_requires_(...)
#define _IRQL_requires_max_(...)
#define _IRQL_requires_min_(...)
#define _IRQL_saves_global_(...)
#define _IRQL_raises_(...)
#define _IRQL_restores_global_(...)
#define _IRQL_always_function_max_(...)
#define _IRQL_is_(...)
#define _IRQL_is_min_(...)
#define _IRQL_is_max_(...)
#define _At_(x, ann)
#define _Outptr_opt_result_maybenull_
#define _Outptr_result_maybenull_
#define _Out_writes_opt_(x)
#define _Out_writes_bytes_opt_(x)
#define _Inout_updates_bytes_(x)
#define _Out_writes_bytes_all_(x)
#define _Out_writes_all_(x)
#define _Inout_updates_(x)
#define _Outptr_result_buffer_(x)
#define _Outptr_result_buffer_maybenull_(x)
#endif

// Win8+ 内存池 -> Win7 等价物
#ifndef NonPagedPoolNx
#define NonPagedPoolNx NonPagedPool
#define NonPagedPoolNxCacheAligned NonPagedPoolCacheAligned
#endif

// ExAllocatePoolUninitialized (Win8+) -> ExAllocatePoolWithTag
#define ExAllocatePoolUninitialized(pool, size, tag) ExAllocatePoolWithTag(pool, size, tag)
