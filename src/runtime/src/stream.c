#include <jvav/stream.h>

// Native accessors keep the provider layout out of generated Jvav code.
// Buffering, retry policy and the lock boundary live in std.io.
uint32_t* jvav_stream_lock_word(jvav_stream* stream) { return &stream->lock; }
uint8_t* jvav_stream_buffer(jvav_stream* stream) { return stream->buffer; }
size_t jvav_stream_capacity(jvav_stream* stream) { return stream->capacity; }
bool jvav_stream_line_buffered(jvav_stream* stream) { return stream->line_buffered; }
bool jvav_stream_readable(jvav_stream* stream) { return stream->read != NULL; }
bool jvav_stream_writable(jvav_stream* stream) { return stream->write != NULL; }

size_t jvav_stream_size(jvav_stream* stream) { return stream->size; }
size_t jvav_stream_cursor(jvav_stream* stream) { return stream->cursor; }
void jvav_stream_set_size(jvav_stream* stream, size_t size) { stream->size = size; }
void jvav_stream_set_cursor(jvav_stream* stream, size_t cursor) { stream->cursor = cursor; }

intptr_t jvav_stream_read(jvav_stream* stream, uint8_t* data, size_t count) {
    if (!stream->read || !data) return -1;
    if (count > INTPTR_MAX) count = INTPTR_MAX;
    const intptr_t n = stream->read(stream, data, count);
    return n < 0 || (size_t)n > count ? -1 : n;
}

size_t jvav_stream_write(jvav_stream* stream, const uint8_t* data, size_t count) {
    if (!stream->write || !data) return 0;
    if (count > INTPTR_MAX) count = INTPTR_MAX;
    const size_t n = stream->write(stream, data, count);
    return n > count ? 0 : n;
}
