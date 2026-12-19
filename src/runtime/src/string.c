#include "object.h"
#include <stdbool.h>

// A null handle is empty. Heap and literal handles contain immutable bytes,
// including embedded zeroes. The generated code passes borrowed arguments to
// these helpers and owns each returned handle.
typedef jvav_object jvav_string;

static jvav_string* allocate_string(size_t length) {
    return jvav_rt_allocate_object(length, 1, 0);
}

jvav_string* jvav_rt_string(const unsigned char* bytes, uint64_t length) {
    if (!length) return NULL;
    if (length > SIZE_MAX) jvav_rt_abort();
    jvav_string* result = allocate_string((size_t)length);
    copy_bytes(result->bytes, bytes, result->length);
    return result;
}

// Lengths crossing this interface count bytes, including for wide strings.
const unsigned char* jvav_rt_string_data(const jvav_string* value) {
    return value ? value->bytes : NULL;
}

size_t jvav_rt_string_bytes(const jvav_string* value) {
    return value ? value->length : 0;
}

jvav_string* jvav_rt_join(const unsigned char* left, size_t a, const unsigned char* right, size_t b) {
    if (!a && !b) return NULL;
    if (b > SIZE_MAX - a) jvav_rt_abort();
    jvav_string* result = allocate_string(a + b);
    copy_bytes(result->bytes, left, a);
    copy_bytes(result->bytes + a, right, b);
    return result;
}

jvav_string* jvav_rt_concat(jvav_string* left, jvav_string* right) {
    if (!left || !right) {
        jvav_string* result = left ? left : right;
        jvav_rt_retain(result);
        return result;
    }
    return jvav_rt_join(left->bytes, left->length, right->bytes, right->length);
}

int32_t jvav_rt_equal_bytes(const unsigned char* left, size_t a, const unsigned char* right, size_t b) {
    if (a != b) return 0;
    if (left == right) return 1;
    for (size_t i = 0; i < a; ++i) {
        if (left[i] != right[i]) return 0;
    }
    return 1;
}

int32_t jvav_rt_equal(const jvav_string* left, const jvav_string* right) {
    if (left == right) return 1;
    if (!left || !right) return 0;
    return jvav_rt_equal_bytes(left->bytes, left->length, right->bytes, right->length);
}

// Validate new external storage once. Subsequent slices only check the
// endpoints. Read wide units as bytes so the source need not be aligned.
static void validate_utf8(const unsigned char* data, size_t count) {
    for (size_t i = 0; i < count;) {
        const unsigned char lead = data[i++];
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) jvav_rt_abort();
        const size_t extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (extra > count - i) jvav_rt_abort();
        const unsigned char next = data[i];
        // Exclude overlong encodings, surrogate code points and values above U+10FFFF.
        if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0) ||
            (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90)) jvav_rt_abort();
        for (size_t j = 0; j < extra; ++j)
            if ((data[i++] & 0xc0) != 0x80) jvav_rt_abort();
    }
}

size_t jvav_rt_view_bytes(const unsigned char* data, size_t count, size_t width) {
    if ((!data && count) || (width != 1 && width != 2 && width != 4) || count > SIZE_MAX / width)
        jvav_rt_abort();
    if (width == 1) {
        validate_utf8(data, count);
    } else if (width == 2) {
        bool trailing = false;
        for (size_t i = 0; i < count; ++i) {
            uint16_t unit;
            copy_bytes(&unit, data + i * 2, 2);
            if (trailing != ((unit & 0xfc00) == 0xdc00)) jvav_rt_abort();
            trailing = (unit & 0xfc00) == 0xd800;
        }
        if (trailing) jvav_rt_abort();
    } else {
        for (size_t i = 0; i < count; ++i) {
            uint32_t unit;
            copy_bytes(&unit, data + i * 4, 4);
            if (unit > 0x10ffff || (unit >= 0xd800 && unit <= 0xdfff)) jvav_rt_abort();
        }
    }
    return count * width;
}

// Indices count code units. Test the range before multiplying by the width.
int32_t jvav_rt_boundary(const unsigned char* data, size_t bytes, size_t index, size_t width) {
    const size_t count = bytes / width;
    if (index >= count) return index == count;
    if (width == 1) return (data[index] & 0xc0) != 0x80;
    if (width == 2) {
        uint16_t unit;
        copy_bytes(&unit, data + index * 2, 2);
        return (unit & 0xfc00) != 0xdc00;
    }
    return 1;
}

const unsigned char* jvav_rt_slice(const unsigned char* data, size_t bytes, size_t first, size_t end, size_t width) {
    if (first > end || !jvav_rt_boundary(data, bytes, first, width) ||
        !jvav_rt_boundary(data, bytes, end, width)) jvav_rt_abort();
    return first ? data + first * width : data;
}
