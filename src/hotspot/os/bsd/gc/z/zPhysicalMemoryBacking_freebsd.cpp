/*
 * Copyright (c) 2019, 2025, Oracle and/or its affiliates. All rights reserved.
 * Copyright (c) 2026, maki, aka. ProfCreeptonius on Github. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 */

#ifdef __FreeBSD__

#include "gc/shared/gcLogPrecious.hpp"
#include "gc/z/zAddress.inline.hpp"
#include "gc/z/zErrno.hpp"
#include "gc/z/zGlobals.hpp"
#include "gc/z/zInitialize.hpp"
#include "gc/z/zLargePages.inline.hpp"
#include "gc/z/zPhysicalMemoryBacking_bsd.hpp"
#include "logging/log.hpp"
#include "runtime/globals.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/debug.hpp"

#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

// The structure of this file closely resembles zPhysicalMemoryBacking_linux.cpp
// For FreeBSD: the backing is an anonymous shared memory object. Physical memory
// is committed/uncommitted at offsets in that object, and heap views are created
// by mapping ranges of the object (MAP_SHARED) at the requested addresses.
//
// Without explicit large pages the object is a memfd: sparse, lazily
// allocated on first touch, and uncommit punches holes with fspacectl().
// The kernel transparently promotes 2M-aligned mappings to superpages.
//
// With explicit large pages (-XX:+UseLargePages) the object is created with
// shm_create_largepage(). Such objects allocate all their pages when sized
// and support neither fspacectl() nor shrinking, so the whole max capacity
// is allocated up front and memory is never uncommitted.

#define ZFILENAME_HEAP "java_heap"

// Returns the page size index (psind) of ZGranuleSize pages, or -1
// See shm_open(2).
static int granule_page_size_idx() {
  size_t sizes[MAXPAGESIZES];
  const int nsizes = getpagesizes(sizes, MAXPAGESIZES);
  for (int i = 0; i < nsizes; i++) {
    if (sizes[i] == ZGranuleSize) {
      return i;
    }
  }
  return -1;
}

ZPhysicalMemoryBacking::ZPhysicalMemoryBacking(size_t max_capacity)
  : _fd(-1),
    _initialized(false) {

  if (ZLargePages::is_explicit()) {
    const int psind = granule_page_size_idx();
    if (psind == -1) {
      ZInitialize::error("Large pages of size %zuM are not supported by the kernel", ZGranuleSize / M);
      return;
    }

    _fd = shm_create_largepage(SHM_ANON, O_RDWR | O_CLOEXEC, psind, SHM_LARGEPAGE_ALLOC_DEFAULT, S_IRUSR | S_IWUSR);
    if (_fd == -1) {
      ZErrno err;
      ZInitialize::error("Failed to create large page heap backing (%s)", err.to_string());
      return;
    }
  } else {
    _fd = memfd_create(ZFILENAME_HEAP, MFD_CLOEXEC);
    if (_fd == -1) {
      ZErrno err;
      ZInitialize::error("Failed to create heap backing file (%s)", err.to_string());
      return;
    }
  }

  // Size the object up front. See shm_open(2).
  // For memfd this is lazy.
  // For large pages, this is eager.
  // We follow the example of the linux code and loop if EINTR occurs.
  while (ftruncate(_fd, max_capacity) == -1) {
    if (errno != EINTR) {
      ZErrno err;
      if (ZLargePages::is_explicit()) {
        ZInitialize::error("Failed to allocate %zuM of large pages for the heap (%s)",
                           max_capacity / M, err.to_string());
      } else {
        ZInitialize::error("Failed to truncate backing file (%s)", err.to_string());
      }
      return;
    }
  }

  if (ZLargePages::is_explicit()) {
    log_info_p(gc, init)("Heap Backing: Large page shm object (%zuM pages, %zuM preallocated)",
                         ZGranuleSize / M, max_capacity / M);
  } else {
    log_info_p(gc, init)("Heap Backing File: /memfd:" ZFILENAME_HEAP);
  }

  _initialized = true;
}

bool ZPhysicalMemoryBacking::is_initialized() const {
  return _initialized;
}

void ZPhysicalMemoryBacking::warn_commit_limits(size_t max_capacity) const {
  // Does nothing (no equivalent of Linux max_map_count)
}

bool ZPhysicalMemoryBacking::commit_inner(zbacking_offset offset, size_t length) const {
  assert(is_aligned(untype(offset), os::vm_page_size()), "Invalid offset");
  assert(is_aligned(length, os::vm_page_size()), "Invalid length");

  log_trace(gc, heap)("Committing memory: %zuM-%zuM (%zuM)",
                      untype(offset) / M, untype(to_zbacking_offset_end(offset, length)) / M, length / M);

  // Large pages: Allocated by ftruncate in the constructor.
  // Memfd: Lazy. Now, posix_fallocate(2) is an idea, but according to my tests
  // and survey of the FreeBSD source, it doesn't actually allocate in the case
  // the file descriptor refers to memory.
  // So... no-op. Sadge.
  // This is actually the same behavior as the macOS implementation.
  return true;
}

size_t ZPhysicalMemoryBacking::commit(zbacking_offset offset, size_t length, uint32_t /* numa_id - ignored */) const {
  // No-op which always succeeds, so I'm guessing this will be removed by compiler most likely.
  if (commit_inner(offset, length)) {
    return length;
  }

  // For future-proofing, here's us re-doing the same thing macos and Linux do, if we ever
  // actually implement committing memory which is not a no-op.

  // Failed, try to commit as much as possible
  zbacking_offset start = offset;
  zbacking_offset_end end = to_zbacking_offset_end(offset, length);

  for (;;) {
    length = align_down((end - start) / 2, ZGranuleSize);
    if (length < ZGranuleSize) {
      // Done, don't commit more
      return start - offset;
    }

    if (commit_inner(start, length)) {
      // Success, try commit more
      start += length;
    } else {
      // Failed, try commit less
      end -= length;
    }
  }
}

size_t ZPhysicalMemoryBacking::uncommit(zbacking_offset offset, size_t length) const {
  assert(is_aligned(untype(offset), os::vm_page_size()), "Invalid offset");
  assert(is_aligned(length, os::vm_page_size()), "Invalid length");

  if (ZLargePages::is_explicit()) {
    // Large page objects support neither hole punching nor shrinking,
    // and uipc_shm.c in the kernel's source code explicitly reports "not supported".
    // So report nothing uncommitted.
    // ZPhysicalMemoryManager::try_enable_uncommit()
    // probes this at startup and then disables uncommit,
    // so this is never reached again after initialization.
    return 0;
  }

  log_trace(gc, heap)("Uncommitting memory: %zuM-%zuM (%zuM)",
                      untype(offset) / M, untype(to_zbacking_offset_end(offset, length)) / M, length / M);

  // Punch a hole, freeing the pages. fspacectl() may stop early and report the
  // unprocessed part in rmsr, so loop until the whole range is done.
  struct spacectl_range range;
  range.r_offset = (off_t)untype(offset);
  range.r_len = (off_t)length;

  while (range.r_len > 0) {
    if (fspacectl(_fd, SPACECTL_DEALLOC, &range, 0, &range) == -1) {
      if (errno == EINTR) {
        continue;
      }
      ZErrno err;
      log_error(gc)("Failed to uncommit memory (%s)", err.to_string());
      return 0;
    }
  }

  return length;
}

// Same as Linux implementation.
void ZPhysicalMemoryBacking::map(zaddress_unsafe addr, size_t size, zbacking_offset offset) const {
  const void* const res = mmap((void*)untype(addr), size, PROT_READ | PROT_WRITE,
                               MAP_FIXED | MAP_SHARED, _fd, (off_t)untype(offset));
  if (res == MAP_FAILED) {
    ZErrno err;
    fatal("Failed to map memory (%s)", err.to_string());
  }
}

// Same as Linux implementation, with the exception of mmap flags, which are adapted to FreeBSD.
void ZPhysicalMemoryBacking::unmap(zaddress_unsafe addr, size_t size) const {
  // Note that we must keep the address space reservation intact and just detach
  // the backing memory. For this reason we map a guard (reserved, inaccessible,
  // no backing object) over the mapping instead of actually unmapping.
  const void* const res = mmap((void*)untype(addr), size, PROT_NONE,
                               MAP_FIXED | MAP_GUARD, -1, 0);
  if (res == MAP_FAILED) {
    ZErrno err;
    fatal("Failed to unmap memory (%s)", err.to_string());
  }
}

#endif // __FreeBSD__
