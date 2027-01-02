/* In-memory ABI doubles only. No platform headers or credential APIs. */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef uint16_t char16_t;

static int fault, live, present;
static char identifier[128];
static const char service[] = "org.jvav.system_store.v1";
struct payload {
    size_t length;
    unsigned char bytes[65536 + 128];
};
static struct payload stored, pending;

static void *allocate(size_t size) {
    assert(fault != -1);
    void *p = calloc(1, size);
    assert(p);
    ++live;
    return p;
}
static void release(void *p) {
    assert(p && live > 0);
    --live;
    free(p);
}
static void save(const void *bytes, size_t size) {
    assert(size <= sizeof stored.bytes);
    stored.length = size;
    memcpy(stored.bytes, bytes, size);
    present = 1;
}
void fixture_reset(const char *name) {
    assert(live == 0 && strlen(name) < sizeof identifier);
    strcpy(identifier, name);
    present = 0;
}
void fixture_fault(int mode) { fault = mode; }
int fixture_balanced(void) { return live == 0; }

/* CoreFoundation retains values for the lifetime of the dictionary. */
enum { Class = 1, Protection, UI, Service, Account, Data, Access, Return, Slots };
#define SYMBOL(name, value) void *fixture_##name = (void *)(uintptr_t)(value)
SYMBOL(kSecClass, Class);
SYMBOL(kSecUseDataProtectionKeychain, Protection);
SYMBOL(kSecUseAuthenticationUI, UI);
SYMBOL(kSecAttrService, Service);
SYMBOL(kSecAttrAccount, Account);
SYMBOL(kSecValueData, Data);
SYMBOL(kSecAttrAccessible, Access);
SYMBOL(kSecReturnData, Return);
SYMBOL(kSecClassGenericPassword, 20);
SYMBOL(kCFBooleanTrue, 21);
SYMBOL(kSecUseAuthenticationUIFail, 22);
SYMBOL(kSecAttrAccessibleWhenUnlockedThisDeviceOnly, 23);
SYMBOL(kCFAllocatorNull, 24);
int fixture_kCFTypeDictionaryKeyCallBacks, fixture_kCFTypeDictionaryValueCallBacks;

struct cf {
    int references;
    void *values[Slots];
    const void *bytes;
    size_t size;
    char text[128];
};
static struct cf *object(void) {
    struct cf *obj = allocate(sizeof *obj);
    obj->references = 1;
    return obj;
}
void fixture_CFRelease(struct cf *obj) {
    assert(obj && obj->references > 0);
    if (--obj->references) return;
    for (int i = Service; i <= Data; ++i)
        if (obj->values[i]) fixture_CFRelease(obj->values[i]);
    release(obj);
}
struct cf *fixture_CFDictionaryCreateMutable(void *allocator, intptr_t capacity, void *keys, void *values) {
    assert(!allocator && !capacity && keys == &fixture_kCFTypeDictionaryKeyCallBacks && values == &fixture_kCFTypeDictionaryValueCallBacks);
    return object();
}
void fixture_CFDictionarySetValue(struct cf *obj, uintptr_t key, void *value) {
    assert(key > 0 && key < Slots && value && !obj->values[key]);
    if (key >= Service && key <= Data) ++((struct cf *)value)->references;
    obj->values[key] = value;
}
struct cf *fixture_CFStringCreateWithBytes(void *allocator, const void *bytes, intptr_t length, uint32_t encoding, bool external) {
    assert(!allocator && bytes && length > 0 && length < 128 && encoding == 0x08000100 && !external);
    struct cf *text = object();
    memcpy(text->text, bytes, length);
    return text;
}
struct cf *fixture_CFDataCreateWithBytesNoCopy(void *allocator, const void *bytes, intptr_t size, void *deallocator) {
    assert(!allocator && bytes && size >= 0 && deallocator == fixture_kCFAllocatorNull);
    struct cf *data = object();
    data->size = size;
    data->bytes = bytes;
    return data;
}
uintptr_t fixture_CFGetTypeID(struct cf *data) { assert(data->bytes); return 17; }
uintptr_t fixture_CFDataGetTypeID(void) { return 17; }
intptr_t fixture_CFDataGetLength(struct cf *data) { return fault == 4 ? 65537 : data->size; }
const void *fixture_CFDataGetBytePtr(struct cf *data) { return data->bytes; }
static bool correct_query(struct cf *query) {
    assert(query->values[Class] == fixture_kSecClassGenericPassword);
    assert(query->values[Protection] == fixture_kCFBooleanTrue);
    assert(query->values[UI] == fixture_kSecUseAuthenticationUIFail);
    assert(!strcmp(((struct cf *)query->values[Service])->text, service));
    return !strcmp(((struct cf *)query->values[Account])->text, identifier);
}
static int store_data(struct cf *dict) {
    assert(dict->values[Access] == fixture_kSecAttrAccessibleWhenUnlockedThisDeviceOnly);
    struct cf *data = dict->values[Data];
    save(data->bytes, data->size);
    return 0;
}
int fixture_SecItemAdd(struct cf *query, void *result) {
    assert(!present && !result && correct_query(query));
    return store_data(query);
}
int fixture_SecItemUpdate(struct cf *query, struct cf *values) {
    assert(correct_query(query) && !query->values[Data]);
    if (fault == 2) return -50;
    if (fault == 5) return -34018;
    return present ? store_data(values) : -25300;
}
int fixture_SecItemCopyMatching(struct cf *query, struct cf **result) {
    assert(result && !*result && query->values[Return] == fixture_kCFBooleanTrue);
    if (!correct_query(query) || !present) return -25300;
    if (fault == 1) return -25308;
    *result = fixture_CFDataCreateWithBytesNoCopy(NULL, stored.bytes, stored.length, fixture_kCFAllocatorNull);
    return 0;
}
int fixture_SecItemDelete(struct cf *query) {
    if (!correct_query(query) || !present) return -25300;
    if (fault == 3) return -50;
    present = 0;
    return 0;
}

/* A fixed opaque token represents a protected blob. Check the registry
 * receives only that token and both directions zero their CNG allocations. */
static const unsigned char token[] = { 0xde, 0xad, 0x41, 0x88 };
static size_t local_size;
static bool wide_equal(const char16_t *left, const char16_t *right) {
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}
static bool correct_value(uintptr_t root, const char16_t *path, const char16_t *name) {
    assert(root == ~(uintptr_t)0x7ffffffe && wide_equal(path, u"Software\\Jvav\\SystemStore\\v1"));
    size_t i = 0;
    while (name[i] && name[i] == identifier[i]) ++i;
    return !name[i] && !identifier[i];
}
void *fixture_LocalFree(unsigned char *data) {
    for (size_t i = 0; i < local_size; ++i) assert(data[i] == 0);
    release(data);
    return NULL;
}
int fixture_NCryptCreateProtectionDescriptor(const char16_t *rule, uint32_t flags, void **descriptor) {
    assert(wide_equal(rule, u"LOCAL=user") && !flags && !*descriptor);
    if (fault == 5) return -1;
    *descriptor = allocate(1);
    return 0;
}
int fixture_NCryptCloseProtectionDescriptor(void *descriptor) { release(descriptor); return 0; }
int fixture_NCryptProtectSecret(void *descriptor, uint32_t flags, const void *bytes, uint32_t size, void *allocator, void *window, void **out, uint32_t *length) {
    assert(descriptor && flags == 0x40 && !allocator && !window && !*out);
    assert(size >= strlen(identifier) && size <= sizeof pending.bytes && !memcmp(bytes, identifier, strlen(identifier)));
    if (fault == 7) return -1;
    pending.length = size;
    memcpy(pending.bytes, bytes, size);
    local_size = *length = sizeof token;
    *out = memcpy(allocate(local_size), token, local_size);
    return 0;
}
int fixture_NCryptUnprotectSecret(void **descriptor, uint32_t flags, const void *bytes, uint32_t size, void *allocator, void *window, unsigned char **out, uint32_t *length) {
    assert(!descriptor && flags == 0x40 && !allocator && !window && !*out);
    assert(size == sizeof token && !memcmp(bytes, token, size));
    if (fault == 1) return -1;
    local_size = *length = stored.length;
    *out = memcpy(allocate(local_size), stored.bytes, local_size);
    if (fault == 4) (*out)[0] ^= 1;
    return 0;
}
int fixture_RegSetKeyValueW(uintptr_t root, const char16_t *path, const char16_t *name, uint32_t type, const void *bytes, uint32_t size) {
    assert(correct_value(root, path, name) && type == 3 && size == sizeof token && !memcmp(bytes, token, size));
    if (fault == 2) return 5;
    save(pending.bytes, pending.length);
    return 0;
}
int fixture_RegGetValueW(uintptr_t root, const char16_t *path, const char16_t *name, uint32_t flags, uint32_t *type, void *bytes, uint32_t *size) {
    assert(flags == 8 && !type && fault != -1);
    if (!correct_value(root, path, name) || !present) return 2;
    if (bytes) {
        if (fault == 8) return 234;
        assert(*size == sizeof token);
        memcpy(bytes, token, sizeof token);
    }
    *size = fault == 6 ? 131073 : sizeof token;
    return 0;
}
int fixture_RegDeleteKeyValueW(uintptr_t root, const char16_t *path, const char16_t *name) {
    assert(fault != -1);
    if (!correct_value(root, path, name) || !present) return 2;
    if (fault == 3) return 5;
    present = 0;
    return 0;
}

/* Secret Service. Every acquired reference and error has one matching release. */
struct list { void *item; struct list *next, *previous; };
void fixture_g_error_free(void *value) { release(value); }
void fixture_g_object_unref(void *value) { release(value); }
void fixture_g_hash_table_unref(void *table) { release(table); }
int fixture_g_str_equal(const char *a, const char *b) { return !strcmp(a, b); }
void fixture_g_list_free_full(struct list *list, void (*drop)(void *)) {
    assert(drop == fixture_g_object_unref);
    while (list) {
        struct list *next = list->next;
        drop(list->item);
        release(list);
        list = next;
    }
}
void *fixture_secret_service_get_sync(int flags, void *cancel, void *error) {
    assert(flags == 2 && !cancel && !error);
    return allocate(1);
}
const char *fixture_secret_service_get_session_algorithms(void *handle) {
    assert(handle);
    return fault == 5 ? "plain" : "encrypted-fixture";
}
void *fixture_secret_collection_for_alias_sync(void *handle, const char *alias, int flags, void *cancel, void *error) {
    assert(handle && !strcmp(alias, "default") && !flags && !cancel && !error);
    return allocate(1);
}
int fixture_secret_collection_get_locked(void *collection) { assert(collection); return fault == 1; }
void *fixture_secret_schema_new(const char *name, int flags, ...) {
    assert(!strcmp(name, service) && !flags);
    va_list args;
    va_start(args, flags);
    assert(!strcmp(va_arg(args, const char *), "id"));
    assert(va_arg(args, int) == 0 && !va_arg(args, void *));
    va_end(args);
    return allocate(1);
}
void fixture_secret_schema_unref(void *value) { release(value); }
void *fixture_secret_attributes_build(void *schema, ...) {
    assert(schema);
    va_list args;
    va_start(args, schema);
    assert(!strcmp(va_arg(args, const char *), "id"));
    const char *name = va_arg(args, const char *);
    assert(name && !va_arg(args, void *));
    va_end(args);
    return strcpy(allocate(strlen(name) + 1), name);
}
void *fixture_secret_value_new(const void *bytes, intptr_t length, const char *type) {
    assert(bytes && length >= 0 && length <= 65536 && !strcmp(type, "application/octet-stream"));
    struct payload *value = allocate(sizeof *value);
    value->length = length;
    memcpy(value->bytes, bytes, length);
    return value;
}
void fixture_secret_value_unref(void *value) { release(value); }
const void *fixture_secret_value_get(struct payload *value, size_t *size) {
    *size = fault == 4 ? 65537 : value->length;
    return value->bytes;
}
void *fixture_secret_item_create_sync(void *collection, void *schema, const char *name, const char *label, struct payload *value, int flags, void *cancel, void *error) {
    assert(collection && schema && !strcmp(name, identifier) && label && flags == 2 && !cancel && !error);
    if (fault == 2) return NULL;
    save(value->bytes, value->length);
    return allocate(1);
}
struct list *fixture_secret_collection_search_sync(void *collection, void *schema, const char *name, int flags, void *cancel, void **error) {
    assert(collection && schema && flags == 2 && !cancel && error && !*error);
    if (fault == 7) { *error = allocate(1); return NULL; }
    if (!present || strcmp(name, identifier)) return NULL;
    struct list *head = allocate(sizeof *head);
    head->item = allocate(1);
    if (fault == 9) {
        head->next = allocate(sizeof *head);
        head->next->item = allocate(1);
    }
    return head;
}
int fixture_secret_item_get_locked(void *item) { assert(item); return fault == 6; }
int fixture_secret_item_load_secret_sync(void *item, void *cancel, void *error) {
    assert(item && !cancel && !error);
    return fault != 8;
}
void *fixture_secret_item_get_secret(void *item) {
    assert(item);
    return fixture_secret_value_new(stored.bytes, stored.length, "application/octet-stream");
}
int fixture_secret_item_delete_sync(void *item, void *cancel, void *error) {
    assert(item && !cancel && !error);
    if (fault == 3) return 0;
    present = 0;
    return 1;
}
