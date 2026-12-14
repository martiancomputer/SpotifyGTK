# LLVM resident-memory amplification in file-backed mappings

## Confirmed finding

The large LLVM resident footprint reproduces in a standalone C program
without SpotifyGTK, GTK, audio, networking, or shader compilation.
The program simply loads the library. Loading Mesa's Radeon Vulkan driver
reproduces the same LLVM footprint.

A byte-identical fresh copy on the same filesystem produces a substantially
smaller resident set. A second test only maps the file and reads one byte.
It executes no LLVM code and still maps 2 MiB from the installed file.

The confirmed mechanism is file-backed residency amplification associated
with the installed inode's huge-page cache state. The ELF loader's ordinary
accesses bring large cached regions into the process mapping. This provides
an external reproducer for the symptom. Whether this is a kernel regression,
a policy tradeoff, or a distribution-specific interaction remains open.

## Dependency chain

The live application reports GskVulkanRenderer on GdkWaylandDisplay.
GTK links to libvulkan.so.1. The Radeon ICD manifest names
libvulkan_radeon.so, which directly declares libLLVM.so.23.1 as DT_NEEDED.
The standalone driver-load test reproduces that dependency chain without GTK.

## Environment

- Artix Linux x86-64, kernel 7.3.6-artix1-1.
- glibc 2.44+r78+gfcfb867c58ab-1.
- Mesa and vulkan-radeon 26.3.1-3, llvm-libs 23.1.5-1.
- GTK 4.24.2, 4096-byte base pages, global THP policy always.
- Installed library and persistent fresh-copy control on ext4.
- Library size 174443544 bytes.
- Matching SHA-256 for installed and copied files below.

    bc9bb4eee353face2ef193612dec712da4ed33ae032994ddcb2b197c7a5ee0f0

## Measurements

Values are KiB from the probe's own smaps, for LLVM mappings only.
Measurements were collected on 2026-12-07.

| Operation | File | RSS | FilePmdMapped | Private dirty |
|---|---|---:|---:|---:|
| dlopen, three repeated trials | Installed | 81368 | 77824 | 1376 |
| dlopen, three repeated trials | Fresh ext4 copy | 24152 | 0 | 1376 |
| dlopen, earlier sample | Fresh ext4 copy | 29144 | 0 | 1376 |
| mmap, read one byte | Installed | 2048 | 2048 | 0 |
| mmap, read one byte | Fresh ext4 copy | 256 | 0 | 0 |
| dlopen Radeon driver | Installed LLVM dependency | 81368 | 77824 | 1376 |
| dlopen, THP disabled via prctl | Installed | 81368 | 0 | 1376 |
| mmap, one byte, THP disabled | Installed | 2048 | 0 | 0 |

A separate tmpfs copy produced 15832 KiB RSS for dlopen and 64 KiB
for the single-byte mmap test. The ext4 comparison controls for filesystem.
Copy measurements vary with layout and cache state. The three later ext4
trials consistently differed by 57216 KiB from the installed library.

The live app measured 324940 KiB RSS, 180204 KiB PSS, 21344 KiB
SwapPss, and 149280 KiB private dirty. Its LLVM mappings accounted for
79984 KiB RSS, 77824 KiB FilePmdMapped, and about 8854 KiB PSS.
Those LLVM resident pages were clean and shared.

PSS depends on other processes sharing the library. A fresh copy has fewer
sharers. These tests attribute the LLVM mapping difference. Private heap
and GPU allocations require separate accounting.

## Why a process THP switch was insufficient

PR_SET_THP_DISABLE cleared FilePmdMapped but left LLVM RSS unchanged.
Changing page-table granularity did not reduce residency of this cached
file. MADV_RANDOM also left the one-byte result unchanged.
An experimental SpotifyGTK startup THP change was removed after validation
failed to establish consistent total-memory improvement. No production
memory workaround was retained.

## Reproducer

Save the code below as llvm-residency.c. The mmap test reads only one byte
at offset 0x600000, so use a library larger than that offset.

```c
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>

static void sample(void)
{
  FILE *f = fopen("/proc/self/smaps", "r");
  char line[1024];
  int llvm = 0;
  unsigned long rss = 0, pss = 0, huge = 0, dirty = 0, value;
  while (fgets(line, sizeof line, f)) {
    unsigned long start, end;
    if (sscanf(line, "%lx-%lx", &start, &end) == 2)
      llvm = strstr(line, "libLLVM.so") != NULL;
    if (!llvm) continue;
    if (sscanf(line, "Rss: %lu", &value) == 1) rss += value;
    if (sscanf(line, "Pss: %lu", &value) == 1) pss += value;
    if (sscanf(line, "FilePmdMapped: %lu", &value) == 1) huge += value;
    if (sscanf(line, "Private_Dirty: %lu", &value) == 1) dirty += value;
  }
  fclose(f);
  printf("LLVM KiB RSS=%lu PSS=%lu FilePmdMapped=%lu Private_Dirty=%lu\n",rss,pss,huge,dirty);
}
int main(int argc, char **argv)
{
  if (argc > 1 && atoi(argv[1]) && prctl(PR_SET_THP_DISABLE, 1L, 0L, 0L, 0L)) {
    perror("prctl"); return 2;
  }
  if (argc > 3) {
    int fd = open(argv[2], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size <= 0x600000) return 3;
    unsigned char *p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) return 4;
    if (argc > 4 && madvise(p, st.st_size, MADV_RANDOM)) return 5;
    volatile unsigned char byte = p[0x600000];
    (void) byte;
    sample();
    munmap(p, st.st_size);
    close(fd);
    return 0;
  }
  void *lib = dlopen(argc > 2 ? argv[2] : "libLLVM.so.23.1", RTLD_LAZY | RTLD_LOCAL);
  if (!lib) { fprintf(stderr,"%s\n",dlerror());return 1; }
  sample();
  dlclose(lib);
}
```

Compile and run the probe using a scratch directory on the same filesystem
as the installed library. Adjust the LLVM version for the tested system.

```sh
cc -O2 -Wall -Wextra llvm-residency.c -ldl -o llvm-residency
probe_dir=$(mktemp -d "$HOME/.cache/llvm-residency.XXXXXX")
cp --reflink=never /usr/lib/libLLVM.so.23.1 "$probe_dir/libLLVM.so.copy"
sha256sum /usr/lib/libLLVM.so.23.1 "$probe_dir/libLLVM.so.copy"
for trial in 1 2 3; do
  ./llvm-residency 0 /usr/lib/libLLVM.so.23.1
  ./llvm-residency 0 "$probe_dir/libLLVM.so.copy"
done
./llvm-residency 0 /usr/lib/libLLVM.so.23.1 mmap
./llvm-residency 0 "$probe_dir/libLLVM.so.copy" mmap
./llvm-residency 1 /usr/lib/libLLVM.so.23.1 mmap
./llvm-residency 0 /usr/lib/libvulkan_radeon.so
```

The installed file must already exhibit the large cached mapping. A cold
cache or different kernel can produce different results. These steps
preserve the installed library and global VM settings. They do not identify
which activity originally promoted the installed file's pages.

## Upstream investigation boundary

The upstream filemap_map_pages path can map existing large file-cache
folios through PMDs. The PTE-mode result with THP disabled shows that
avoiding PMDs alone is insufficient on this host. Tracing against the
running distribution kernel is needed to identify the precise fault path.
A kernel-version bisect and a patched-kernel validation remain outstanding.

This reproducer can accompany an upstream report. A kernel patch requires
confirmation of the responsible path and intended mapping policy.
The source below is a mechanism reference, not a verified match for the
running distribution build.

- [Linux file mapping implementation](https://github.com/torvalds/linux/blob/master/mm/filemap.c)
- [Linux transparent huge-page documentation](https://docs.kernel.org/7.2/admin-guide/mm/transhuge.html)
