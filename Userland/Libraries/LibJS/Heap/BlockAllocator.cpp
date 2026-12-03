/*
 * Copyright (c) 2021-2023, Andreas Kling <kling@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Platform.h>
#include <AK/Random.h>
#include <AK/Vector.h>
#include <LibJS/Heap/BlockAllocator.h>
#include <LibJS/Heap/HeapBlock.h>
#include <sys/mman.h>

#ifdef HAS_ADDRESS_SANITIZER
#    include <sanitizer/asan_interface.h>
#    include <sanitizer/lsan_interface.h>
#endif

// FIXME: Implement MADV_FREE and/or MADV_DONTNEED on SerenityOS.
#if defined(AK_OS_SERENITY) || defined(AK_OS_GNU_HURD) || (!defined(MADV_FREE) && !defined(MADV_DONTNEED))
#    define USE_FALLBACK_BLOCK_DEALLOCATION
#endif

namespace JS {

BlockAllocator::~BlockAllocator()
{
#ifdef AK_OS_SERENITY
    // blocks are carved out of larger mappings (see allocate_block()) and stay
    // mapped until the process exits.
    return;
#endif
    for (auto* block : m_blocks) {
        ASAN_UNPOISON_MEMORY_REGION(block, HeapBlock::block_size);
        if (munmap(block, HeapBlock::block_size) < 0) {
            perror("munmap");
            VERIFY_NOT_REACHED();
        }
    }
}

void* BlockAllocator::allocate_block([[maybe_unused]] char const* name)
{
#ifdef AK_OS_SERENITY
    // One mmap() per 4 KiB block (plus a set_mmap_name() on every reuse and a
    // munmap()+mmap() on every free) gave a large page 100,000+ memory regions in one process. Every one of those
    // system calls then became slow, and a single garbage collection that freed many blocks froze the page for
    // minutes inside the kernel. It also drained the kernel heap, which pays for each region.
    // Blocks are now carved out of 1 MiB mappings and recycled without any system call. They are not handed back to
    // the system while the process lives.
    if (m_blocks.is_empty()) {
        static constexpr size_t blocks_per_serenity_chunk = 256;
        auto chunk_size = blocks_per_serenity_chunk * HeapBlock::block_size;
        auto* chunk = (u8*)serenity_mmap(nullptr, chunk_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_RANDOMIZED | MAP_PRIVATE, -1, 0, HeapBlock::block_size, "LibJS: HeapBlocks");
        if (chunk == MAP_FAILED) {
            chunk = (u8*)serenity_mmap(nullptr, chunk_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0, HeapBlock::block_size, "LibJS: HeapBlocks");
        }
        VERIFY(chunk != MAP_FAILED);
        m_blocks.ensure_capacity(blocks_per_serenity_chunk);
        for (size_t index = 0; index < blocks_per_serenity_chunk; ++index)
            m_blocks.unchecked_append(chunk + index * HeapBlock::block_size);
    }
    // To reduce predictability, take a random block from the cache.
    return m_blocks.unstable_take(get_random_uniform(m_blocks.size()));
#else
    if (!m_blocks.is_empty()) {
        // To reduce predictability, take a random block from the cache.
        size_t random_index = get_random_uniform(m_blocks.size());
        auto* block = m_blocks.unstable_take(random_index);
        ASAN_UNPOISON_MEMORY_REGION(block, HeapBlock::block_size);
        LSAN_REGISTER_ROOT_REGION(block, HeapBlock::block_size);
        return block;
    }

    auto* block = (HeapBlock*)mmap(nullptr, HeapBlock::block_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    VERIFY(block != MAP_FAILED);
    LSAN_REGISTER_ROOT_REGION(block, HeapBlock::block_size);
    return block;
#endif
}

void BlockAllocator::deallocate_block(void* block)
{
    VERIFY(block);

#ifdef AK_OS_SERENITY
    // see allocate_block().
    m_blocks.append(block);
    return;
#endif

#if defined(USE_FALLBACK_BLOCK_DEALLOCATION)
    // If we can't use any of the nicer techniques, unmap and remap the block to return the physical pages while keeping the VM.
    if (munmap(block, HeapBlock::block_size) < 0) {
        perror("munmap");
        VERIFY_NOT_REACHED();
    }
    if (mmap(block, HeapBlock::block_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) != block) {
        perror("mmap");
        VERIFY_NOT_REACHED();
    }
#elif defined(MADV_FREE)
    if (madvise(block, HeapBlock::block_size, MADV_FREE) < 0) {
        perror("madvise(MADV_FREE)");
        VERIFY_NOT_REACHED();
    }
#elif defined(MADV_DONTNEED)
    if (madvise(block, HeapBlock::block_size, MADV_DONTNEED) < 0) {
        perror("madvise(MADV_DONTNEED)");
        VERIFY_NOT_REACHED();
    }
#endif

    ASAN_POISON_MEMORY_REGION(block, HeapBlock::block_size);
    LSAN_UNREGISTER_ROOT_REGION(block, HeapBlock::block_size);
    m_blocks.append(block);
}

}
