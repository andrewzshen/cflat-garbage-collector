// cflat runtime library, including garbage collector.

#include <algorithm>
#include <assert.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

//
// standard functions that can be called as `extern` from cflat programs.
//

// prints the value of `n` to standard out.
extern "C" int64_t print_num(int64_t n) {
    std::cout << n << std::endl;
    return 0;
}

// casts `n` to a char and prints it to standard out.
extern "C" int64_t print_char(int64_t n) {
    std::cout << char(n);
    return 0;
}

//
// built-in functions that are assumed to exist by the cflat compiler.
//

// x64 word size in bytes.
#define WORDSIZE 8

// prints a message to standard out and exits normally. we do it this way
// instead of outputting to standard err and existing abnormally because that
// would interfere with the gradescope autograder.
extern "C" void _cflat_panic(const char *message) {
    std::cout << message << std::endl;
    exit(0);
}

// zero out `num_words` words starting from `start` (going from low to high
// addresses).
extern "C" void _cflat_zero_words(void *start, int64_t num_words) {
    memset(start, 0, num_words * WORDSIZE);
}

// forward defs for garbage collector used by _cflat_init_gc and _cflat_alloc.
// `heap_size` is given in words and is determined by the environment variable
// `CFLAT_HEAP_WORDS`. `base_frame_ptr` holds a pointer to the base of the
// `main` function's stack frame (used to terminate walking the stack during
// gc). `gc_log` flags whether gc should output a log of its collections, as
// determined by the environment variable `CFLAT_GC_LOG`. all values are
// initialized by _cflat_init_gc.
static size_t heap_size;
static uintptr_t *from_space;
static uintptr_t *to_space;
static uintptr_t *bump_ptr;
static uintptr_t *base_frame_ptr;
static bool gc_log;

// helper for _cflat_init_gc: retrieve the value of an environment variable and
// return it as a string, using "" if the environment variable isn't set.
std::string get_env(const std::string &env_name) {
    const char *val = std::getenv(env_name.c_str());
    return val ? val : "";
}

extern "C" void _cflat_init_gc() {
    assert(!from_space && !to_space && !bump_ptr && !base_frame_ptr &&
           "_cflat_init_gc should be called exactly once, at the beginning of "
           "main");

    // initialize `base_frame_ptr` to the base of the `_start` function's stack
    // frame (assumes we're being called from `main`).
    base_frame_ptr = (uintptr_t *)__builtin_frame_address(2);

    // check whether gc should print a log of its collections, as determined by
    // whether `CFLAT_GC_LOG` exists as an environment variable and if so
    // whether its value is "1".
    std::string gc_log_str = get_env("CFLAT_GC_LOG");
    gc_log = gc_log_str == "1";

    // retrieve the value of `CFLAT_HEAP_WORDS` as a string.
    std::string heap_size_str = get_env("CFLAT_HEAP_WORDS");
    if (heap_size_str == "") {
        _cflat_panic(
            "The CFLAT_HEAP_WORDS environment variable must be set to the "
            "desired size of the heap (in words).");
    }

    // initialize `heap_size` from the string retrieved from the environment,
    // checking that it is a legal value.
    if (std::all_of(heap_size_str.cbegin(), heap_size_str.cend(), ::isdigit)) {
        heap_size = stoi(heap_size_str, nullptr, 10);
    }
    if (heap_size == 0 || heap_size % 2 == 1) {
        _cflat_panic(
            "CFLAT_HEAP_WORDS must contain a positive even number with no "
            "trailing spaces.");
    }

    // initialize from_space, to_space, and bump_ptr.
    from_space = (uintptr_t *)malloc(heap_size * WORDSIZE);
    if (!from_space) {
        _cflat_panic("unsuccessful allocation of heap.");
    }

    to_space = from_space + heap_size / 2;
    bump_ptr = from_space;

    if (gc_log) {
        std::cout << "_cflat_init_gc: allocated heap of " << heap_size
                  << " words" << std::endl;
    }
}

static void gc_collect(uintptr_t *top_frame);

extern "C" void *_cflat_alloc(size_t num_words) {
    assert(from_space && to_space && bump_ptr && base_frame_ptr && "_cflat_alloc should only be called after _cflat_init_gc");

    // note: to get a pointer to the base of the topmost stack frame (i.e., the
    // stack frame of the function that triggered GC), use
    // `(uintptr_t*)__builtin_frame_address(1)`. this _must_ be called from
    // _cflat_alloc, _not_ from a function called by _cflat_alloc.

    uintptr_t *from_end = from_space + heap_size / 2;

    if (gc_log) {
        std::cout << "_cflat_alloc: attempting to allocate " << num_words << " words...";
    }

    if (bump_ptr + num_words <= from_end) {
        if (gc_log) {
            std::cout << "successful" << std::endl;
        }

        uintptr_t *result = bump_ptr;
        bump_ptr += num_words;
        _cflat_zero_words(result, num_words);
        return (void*)result;
    }

    if (gc_log) {
        std::cout << "triggering collection" << std::endl;
    }

    uintptr_t *top_frame_ptr = (uintptr_t *)__builtin_frame_address(1);
    gc_collect(top_frame_ptr);

    from_end = from_space + heap_size / 2;

    if (gc_log) {
        std::cout << "_cflat_alloc: second attempt to allocate " << num_words << " words...";
    }

    if (bump_ptr + num_words <= from_end) {
        if (gc_log) {
            std::cout << "successful" << std::endl;
        }

        uintptr_t *result = bump_ptr;
        bump_ptr += num_words;
        _cflat_zero_words(result, num_words);
        return (void*)result;
    }

    _cflat_panic("Out of memory.");
    return nullptr;
}

//
// the garbage collector implementation.
//

static const uintptr_t TAG_STRUCT_ATOMIC = 0;
static const uintptr_t TAG_STRUCT_PTRS = 4;
static const uintptr_t TAG_ARRAY_ATOMIC = 2;
static const uintptr_t TAG_ARRAY_PTRS = 6;

static bool in_space(uintptr_t addr, uintptr_t *space_start, size_t heap_size) {
    uintptr_t start = (uintptr_t)space_start;
    uintptr_t end = (uintptr_t)(space_start + heap_size / 2);
    return addr >= start && addr < end;
}

static bool is_forwarding_pointer(uintptr_t header) {
    return in_space(header, to_space, heap_size);
}

static size_t get_payload_words(uintptr_t header) {
    int64_t length = header >> 3;
    int64_t tag = header & 0x7;

    if (tag == TAG_STRUCT_PTRS) {
        int64_t size = length >> 5;

        if (size > 0) {
            return (size_t)size;
        }
        
        return (size_t)(header & 0x8 ? length + 2 : size);
    }
    if (tag == TAG_STRUCT_ATOMIC) {
        int64_t size = length >> 5;
        
        if (size > 0) {
            return (size_t)size;
        }

        return (size_t)(header & 0x8 ? length + 1 : length);
    }

    return (size_t)length;
}

static void print_header_log(uintptr_t header) {
    int64_t length = header >> 3;
    int64_t tag = header & 0x7;

    if (tag == TAG_ARRAY_ATOMIC || tag == TAG_ARRAY_PTRS) {
        std::cout << "[Array, len = " << length << ", ptrs = " << ((tag == TAG_ARRAY_PTRS) ? "true" : "false") << "]";
    } else if (tag == TAG_STRUCT_PTRS) {
        int64_t size = length >> 5;
        int64_t ptr_bitmap = length & 0x1F;

        if (size == 0) {
            int64_t actual_size = header & 0x8 ? length + 2 : length;
            std::cout << "[Struct, size = " << actual_size << ", ptr offsets = none]";
        } else if (ptr_bitmap == 0) {
            std::cout << "[Struct, size = " << size << ", ptr offsets = none]";
        } else {
            std::cout << "[Struct, size = " << size << ", ptr offsets =";

            size_t num_ptr_fields = ptr_bitmap + 1;
            
            for (size_t i = 0; i < num_ptr_fields && i < 5; i++) {
                std::cout << " " << i;
            }

            std::cout << "]";
        }
    } else if (tag == TAG_STRUCT_ATOMIC) {
        int64_t size = length >> 5;
        int64_t ptr_bitmap = length & 0x1F;

        if (size > 0) {
            if (ptr_bitmap == 0) {
                std::cout << "[Struct, size = " << size << ", ptr offsets = none]";
            } else {
                std::cout << "[Struct, size = " << size << ", ptr offsets =";

                for (int i = 0; i < 5; i++) {
                    if (ptr_bitmap & (1 << i)) {
                        std::cout << " " << (i + 1);
                    }
                }

                std::cout << "]";
            }
        } else {
            if (header & 0x8) {
                std::cout << "[Struct, size = " << (length + 1) << ", ptr offsets = none]";
            } else {
                std::cout << "[Struct, size = " << length << ", ptr offsets = none]";
            }
        }
    } else {
        std::cout << "[Unknown tag " << tag << ", len = " << length << "]";
    }
}

static void process_transitive(uintptr_t *slot_ptr, uintptr_t *&free_ptr) {
    if (*slot_ptr == 0) {
        return;
    }
    
    uintptr_t obj_addr = *slot_ptr;

    if (!in_space(obj_addr, from_space, heap_size)) {
        return;
    } 

    uintptr_t *old_start = from_space;
    uintptr_t *old_end = from_space + heap_size / 2;

    uintptr_t *obj_ptr = (uintptr_t*)obj_addr;
    uintptr_t *header_ptr = obj_ptr - 1;
    uintptr_t header = *header_ptr;

    uintptr_t *new_start = to_space;
    uintptr_t *new_end = to_space + heap_size / 2;

    if (header >= (uintptr_t)new_start && header < (uintptr_t)new_end) {
        *slot_ptr = header;

        if (gc_log) {
            int64_t old_rel = ((uintptr_t)obj_ptr - (uintptr_t)from_space) / WORDSIZE;
            uintptr_t *forwarded_addr = (uintptr_t *)header;
            int64_t new_rel = ((uintptr_t)forwarded_addr - (uintptr_t)to_space) / WORDSIZE;

            std::cout << "---- copying object at relative address " << old_rel << " with header [Forwarded]" << std::endl;
            std::cout << "---- object forwarded to relative address " << new_rel << std::endl;
        }

        return;
    }

    size_t payload_words = get_payload_words(header);

    if (payload_words > heap_size) {
        if (gc_log) {
            std::cout << "WARNING: Invalid payload_words = " << payload_words << std::endl;
        }
        _cflat_panic("Invalid object size detected");
    }

    if (gc_log) {
        int64_t rel_addr_from = ((uintptr_t)obj_ptr - (uintptr_t)from_space) / WORDSIZE;
        uintptr_t *dest_obj_ptr = free_ptr + 1;
        int64_t rel_addr_to = ((uintptr_t)dest_obj_ptr - (uintptr_t)to_space) / WORDSIZE;

        std::cout << "---- copying object at relative address " << rel_addr_from << " with header ";
        print_header_log(header);
        std::cout << std::endl;
        std::cout << "---- moving object from relative address " << rel_addr_from << " to " << rel_addr_to << std::endl;
    }

    uintptr_t *dest_header_ptr = free_ptr;
    uintptr_t *dest_obj_ptr = free_ptr + 1;

    size_t copy_size_words = 1 + payload_words;
    std::memcpy(dest_header_ptr, header_ptr, copy_size_words * WORDSIZE);

    *header_ptr = (uintptr_t)dest_obj_ptr;
    *slot_ptr = (uintptr_t)dest_obj_ptr;
    free_ptr += copy_size_words;

    uintptr_t *to_end = to_space + heap_size / 2;

    if (free_ptr > to_end) {
        _cflat_panic("free_ptr exceeded to_space bounds during GC");
    }
}

static void gc_collect(uintptr_t *top_frame) {
    uintptr_t *free_ptr = to_space;
    uintptr_t *scan_ptr = to_space;

    uintptr_t *frame = top_frame;
    int frame_index = 0;
    
    while (frame < base_frame_ptr) {
        int64_t gc_root_count = *((int64_t *)(frame - 1));
        
        if (gc_log) {
            std::cout << "gc: processing stack frame " << frame_index;
            std::cout << " (from top of stack), with " << gc_root_count;
            std::cout << " pointers" << std::endl;
        }
        
        if (gc_root_count < 0 || gc_root_count > 1000) {
            _cflat_panic("Invalid gc_root_count in stack frame");
        }

        for (int64_t i = 0; i < gc_root_count; i++) {
            if (gc_log) {
                std::cout << "-- processing pointer offset " << i << std::endl;
            }

            uintptr_t *root_slot = frame - 2 - i;
            process_transitive(root_slot, free_ptr);
        }

        if (frame == base_frame_ptr) {
            break; 
        }

        frame = (uintptr_t *)*frame;
        frame_index++;
    }

    if (gc_log) {
        std::cout << "gc: starting scan" << std::endl;
    }

    while (scan_ptr < free_ptr) {
        uintptr_t header = *scan_ptr;
        size_t payload_words = get_payload_words(header);
        int64_t tag = header & 0x7; 

        if (scan_ptr + 1 + payload_words > free_ptr) {
            if (gc_log) {
                std::cout << "ERROR: Object at scan_ptr extends beyond free_ptr" << std::endl;
                std::cout << "scan_ptr offset: " << (scan_ptr - to_space) << std::endl;
                std::cout << "payload_words: " << payload_words << std::endl;
                std::cout << "free_ptr offset: " << (free_ptr - to_space) << std::endl;
            }

            _cflat_panic("Corrupted object size in to_space");
        }

        if (gc_log) {
            std::cout << "-- scanning header ";
            print_header_log(header);
            std::cout << std::endl;
        }

        uintptr_t *fields = scan_ptr + 1;

        if (tag == TAG_ARRAY_PTRS) {
            for (size_t i = 0; i < payload_words; i++) {
                process_transitive(&fields[i], free_ptr);
            }
        } else if (tag == TAG_STRUCT_PTRS) {
            int64_t length = header >> 3;
            int64_t size = length >> 5;
            int64_t ptr_bitmap = length & 0x1F;

            if (size > 0 && ptr_bitmap > 0) {
                size_t num_ptr_fields = ptr_bitmap + 1;
                
                for (size_t i = 0; i < num_ptr_fields && i < payload_words; i++) {
                    process_transitive(&fields[i], free_ptr);
                }
            }
        } else if (tag == TAG_STRUCT_ATOMIC) {
            int64_t len = header >> 3;
            int64_t size = len >> 5;
            int64_t ptr_bitmap = len & 0x1F;

            if (size > 0 && ptr_bitmap > 0) {
                for (size_t offset = 1; offset < payload_words && offset < 6; offset++) {
                    if (ptr_bitmap & (1 << (offset - 1))) {
                        process_transitive(&fields[offset], free_ptr);
                    }
                }
            }
        }
        
        size_t size = 1 + payload_words;
        
        if (gc_log) {
            std::cout << "-- incrementing scanning ptr by " << size << std::endl;
        }

        if (scan_ptr + size > free_ptr) {
            _cflat_panic("Scan pointer would exceed allocated space");
        }

        scan_ptr += size;
    }

    size_t live_words = free_ptr - to_space;

    if (gc_log) {
        std::cout << "gc: swapping from and to spaces (" << live_words << " words still live)" << std::endl;
    }

    std::swap(from_space, to_space);
    bump_ptr = from_space + live_words;
}
