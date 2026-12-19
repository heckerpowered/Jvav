#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A provider owns each stream and its storage for the lifetime of the program.
// Initialize the lock, size and cursor to zero. Supply exactly one callback.
// Callbacks run under the stream lock and must not reenter the same stream.
// A read returns a prefix length, zero for EOF, or -1 on failure. A write
// returns the accepted prefix length, or zero when no progress is possible.
typedef struct jvav_stream jvav_stream;
struct jvav_stream {
    uint32_t lock;
    uint8_t* buffer;
    size_t capacity;
    size_t size;
    size_t cursor;
    bool line_buffered;
    intptr_t (*read)(jvav_stream*, uint8_t*, size_t);
    size_t (*write)(jvav_stream*, const uint8_t*, size_t);
};

// A board provides these three stable, non-null objects instead of linking
// the hosted provider. An unavailable channel has neither callback.
jvav_stream* jvav_sys_standard_input(void);
jvav_stream* jvav_sys_standard_output(void);
jvav_stream* jvav_sys_standard_error(void);
