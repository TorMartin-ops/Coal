/* The bytes of the files that the crash workload writes: a function of the file's seed and of the length it was created
 * with. The writer (ext2_crash_workload.h) and the reader (ext2_verify_core.h) share it. */
#ifndef EXT2_CRASH_GEN_H
#define EXT2_CRASH_GEN_H

static unsigned char wl_gen_byte(unsigned seed, long orig, long i) {
    return i < orig ? (unsigned char)((unsigned)i * 2654435761u >> 13 ^ seed ^ (unsigned)(i >> 9)) : 0;
}

#endif /* EXT2_CRASH_GEN_H */
