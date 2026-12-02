/* Linux stand-in for dynarmic's switch2_code_block.cpp, to test the Switch 2
 * JIT without the console: code is written into staging memory and reaches
 * the running memory only through invalidate, as with kaihen's alias. The
 * running memory starts as UDF, so code that was never published traps.
 * SPDX-License-Identifier: MIT */
#include "dynarmic/backend/arm64/switch2_code_block.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

namespace oaknut {
struct CodeBlock::Impl {
    std::size_t size;
    std::uint8_t *alias;
};
static unsigned long n_pub, b_pub;

CodeBlock::CodeBlock(std::size_t size) {
    if (getenv("SWITCH2_SIM_NOJIT")) throw std::bad_alloc{};
    int fd = memfd_create("code", 0);
    if (fd < 0 || ftruncate(fd, size)) throw std::bad_alloc{};
    void *a = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void *x = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    void *w = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    close(fd);
    if (a == MAP_FAILED || x == MAP_FAILED || w == MAP_FAILED) throw std::bad_alloc{};
    impl = new Impl{size, (std::uint8_t *)a};
    m_rx = (std::uint32_t *)x;
    m_rw = (std::uint32_t *)w;
    fprintf(stderr, "[SIM] code block %zu KB, separate views\n", size / 1024);
}
CodeBlock::~CodeBlock() {
    fprintf(stderr, "[SIM] published %lu times, %lu KB\n", n_pub, b_pub / 1024);
    munmap(impl->alias, impl->size);
    munmap(m_rx, impl->size);
    munmap(m_rw, impl->size);
    delete impl;
}
void CodeBlock::invalidate(std::uint32_t *mem, std::size_t size) {
    const std::size_t off = (std::uint8_t *)mem - (std::uint8_t *)m_rx;
    if (off + size > impl->size) abort();
    memcpy(impl->alias + off, (std::uint8_t *)m_rw + off, size);
    __builtin___clear_cache((char *)impl->alias + off, (char *)impl->alias + off + size);
    __builtin___clear_cache((char *)mem, (char *)mem + size);
    n_pub++;
    b_pub += size;
}
}  // namespace oaknut
