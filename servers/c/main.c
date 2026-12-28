// HTTP/1.1 benchmark server in C11 on Linux epoll, using only libc.
//
//   c-server PORT [WORKERS]
//
// Each worker is one thread with its own SO_REUSEPORT listener and epoll loop.
// ABLA_COMPARE_SCENARIO adds the route-tail-128 or route-fanout-1024 decoys.
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    MAX_HEAD = 16384,
    MAX_BODY = 1048576,
    MAX_HEADERS = 64,
    MAX_PARAMS = 8,
    MAX_QUERY = 64,
    READ_CHUNK = 16384,
    MAX_EVENTS = 256,
};

static void die(const char *what) {
    perror(what);
    exit(1);
}

typedef struct {
    const char *data;
    size_t size;
} Text;

#define TEXT(literal) ((Text){literal, sizeof(literal) - 1})

static bool same(Text a, Text b) {
    return a.size == b.size && memcmp(a.data, b.data, a.size) == 0;
}

static bool same_ignoring_case(Text a, Text b) {
    return a.size == b.size && strncasecmp(a.data, b.data, a.size) == 0;
}

// ------------------------------------------------------------------ memory

typedef struct {
    char *data;
    size_t size, capacity;
} Buffer;

static void reserve(Buffer *buffer, size_t extra) {
    size_t needed = buffer->size + extra;
    if (needed <= buffer->capacity) return;
    size_t capacity = buffer->capacity ? buffer->capacity : 4096;
    while (capacity < needed) capacity *= 2;
    char *data = realloc(buffer->data, capacity);
    if (!data) die("realloc");
    buffer->data = data;
    buffer->capacity = capacity;
}

static void append(Buffer *buffer, Text text) {
    reserve(buffer, text.size);
    memcpy(buffer->data + buffer->size, text.data, text.size);
    buffer->size += text.size;
}

static void append_byte(Buffer *buffer, char byte) {
    reserve(buffer, 1);
    buffer->data[buffer->size++] = byte;
}

static void append_integer(Buffer *buffer, int64_t value) {
    char digits[24], *end = digits + sizeof digits, *at = end;
    uint64_t rest = value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
    do *--at = (char)('0' + rest % 10); while (rest /= 10);
    if (value < 0) *--at = '-';
    append(buffer, (Text){at, (size_t)(end - at)});
}

// Per-request allocations, released together when the response is written.
typedef struct Block {
    struct Block *next;
    size_t used, capacity;
    _Alignas(16) char data[];
} Block;

typedef struct {
    Block *head;
} Arena;

static void *allocate(Arena *arena, size_t size) {
    size = (size + 15) & ~(size_t)15;
    Block *block = arena->head;
    if (!block || block->capacity - block->used < size) {
        size_t capacity = size > 65536 ? size : 65536;
        block = malloc(sizeof *block + capacity);
        if (!block) die("malloc");
        *block = (Block){.next = arena->head, .capacity = capacity};
        arena->head = block;
    }
    void *result = block->data + block->used;
    block->used += size;
    return result;
}

static void reset(Arena *arena) {
    while (arena->head && arena->head->next) {
        Block *block = arena->head;
        arena->head = block->next;
        free(block);
    }
    if (arena->head) arena->head->used = 0;
}

// -------------------------------------------------------------- HTTP request

typedef struct {
    Text name, value;
} Field;

typedef struct {
    Text method, path, query, body;
    Field headers[MAX_HEADERS];
    int header_count;
    Text params[MAX_PARAMS];
    int param_count;
    bool close;
    Arena *arena;
    Buffer *out;
} Request;

static bool token_byte[256];

static void prepare_token_bytes(void) {
    for (int byte = '0'; byte <= '9'; byte++) token_byte[byte] = true;
    for (int byte = 'a'; byte <= 'z'; byte++) token_byte[byte] = token_byte[byte - 32] = true;
    for (const char *at = "!#$%&'*+-.^_`|~"; *at; at++) token_byte[(unsigned char)*at] = true;
}

static Text trim(const char *begin, const char *end) {
    while (begin < end && (*begin == ' ' || *begin == '\t')) begin++;
    while (end > begin && (end[-1] == ' ' || end[-1] == '\t')) end--;
    return (Text){begin, (size_t)(end - begin)};
}

static Text header(const Request *request, Text name) {
    for (int i = 0; i < request->header_count; i++)
        if (same_ignoring_case(request->headers[i].name, name)) return request->headers[i].value;
    return (Text){"", 0};
}

// Returns the bytes used by one request, 0 when more are needed, or a negative
// HTTP status when it cannot be served.
static long parse_request(const char *data, size_t size, Request *request) {
    const char *head_end = memmem(data, size < MAX_HEAD ? size : MAX_HEAD, "\r\n\r\n", 4);
    if (!head_end) return size >= MAX_HEAD ? -431 : 0;
    const char *line_end = memchr(data, '\r', (size_t)(head_end + 1 - data));
    if (line_end[1] != '\n') return -400;
    const char *space = memchr(data, ' ', (size_t)(line_end - data));
    if (!space || space == data) return -400;
    request->method = (Text){data, (size_t)(space - data)};
    for (const char *at = data; at < space; at++)
        if (!token_byte[(unsigned char)*at]) return -400;
    const char *target = space + 1;
    const char *target_end = memchr(target, ' ', (size_t)(line_end - target));
    if (!target_end || *target != '/') return -400;
    Text version = {target_end + 1, (size_t)(line_end - target_end - 1)};
    bool old = same(version, TEXT("HTTP/1.0"));
    if (!old && !same(version, TEXT("HTTP/1.1"))) return -505;
    const char *question = memchr(target, '?', (size_t)(target_end - target));
    request->path = (Text){target, (size_t)((question ? question : target_end) - target)};
    request->query = question ? (Text){question + 1, (size_t)(target_end - question - 1)} : (Text){"", 0};

    request->header_count = 0;
    request->param_count = 0;
    request->close = old;
    size_t length = 0;
    bool has_length = false, has_host = false;
    const char *at = line_end + 2;
    while (at < head_end + 2) {
        const char *end = memchr(at, '\r', (size_t)(head_end + 1 - at));
        if (!end || end[1] != '\n') return -400;
        const char *colon = at;
        while (colon < end && token_byte[(unsigned char)*colon]) colon++;
        if (colon == at || colon == end || *colon != ':') return -400;
        if (request->header_count == MAX_HEADERS) return -431;
        Field field = {{at, (size_t)(colon - at)}, trim(colon + 1, end)};
        for (size_t i = 0; i < field.value.size; i++) {
            unsigned char byte = (unsigned char)field.value.data[i];
            if ((byte < 32 && byte != '\t') || byte == 127) return -400;
        }
        request->headers[request->header_count++] = field;
        switch (field.name.size) {
        case 4:
            if (same_ignoring_case(field.name, TEXT("Host"))) {
                if (has_host) return -400;
                has_host = true;
            }
            break;
        case 10:
            if (same_ignoring_case(field.name, TEXT("Connection"))) {
                if (same_ignoring_case(field.value, TEXT("close"))) request->close = true;
                else if (old && same_ignoring_case(field.value, TEXT("keep-alive"))) request->close = false;
            }
            break;
        case 14:
            if (same_ignoring_case(field.name, TEXT("Content-Length"))) {
                if (has_length || !field.value.size) return -400;
                for (size_t i = 0; i < field.value.size; i++) {
                    char digit = field.value.data[i];
                    if (digit < '0' || digit > '9') return -400;
                    length = length * 10 + (size_t)(digit - '0');
                    if (length > MAX_BODY) return -413;
                }
                has_length = true;
            }
            break;
        case 17:
            if (same_ignoring_case(field.name, TEXT("Transfer-Encoding"))) return -501;
            break;
        }
        at = end + 2;
    }
    if (!has_host && !old) return -400;
    const char *body = head_end + 4;
    if (size - (size_t)(body - data) < length) return 0;
    request->body = (Text){body, length};
    return (long)(body - data) + (long)length;
}

static int hex(char byte) {
    if (byte >= '0' && byte <= '9') return byte - '0';
    if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
    if (byte >= 'A' && byte <= 'F') return byte - 'A' + 10;
    return -1;
}

static Text decode_component(Arena *arena, Text text, bool plus) {
    if (!memchr(text.data, '%', text.size) && !(plus && memchr(text.data, '+', text.size))) return text;
    char *out = allocate(arena, text.size);
    size_t size = 0;
    for (size_t i = 0; i < text.size; i++) {
        char byte = text.data[i];
        if (byte == '%' && i + 2 < text.size && hex(text.data[i + 1]) >= 0 && hex(text.data[i + 2]) >= 0) {
            byte = (char)(hex(text.data[i + 1]) * 16 + hex(text.data[i + 2]));
            i += 2;
        } else if (byte == '+' && plus) byte = ' ';
        out[size++] = byte;
    }
    return (Text){out, size};
}

typedef struct {
    Field fields[MAX_QUERY];
    int count;
} Query;

static void parse_query(const Request *request, Query *query) {
    query->count = 0;
    const char *at = request->query.data, *end = at + request->query.size;
    while (at < end && query->count < MAX_QUERY) {
        const char *stop = memchr(at, '&', (size_t)(end - at));
        if (!stop) stop = end;
        const char *equals = memchr(at, '=', (size_t)(stop - at));
        const char *name_end = equals ? equals : stop;
        const char *value = equals ? equals + 1 : stop;
        query->fields[query->count++] = (Field){
            decode_component(request->arena, (Text){at, (size_t)(name_end - at)}, true),
            decode_component(request->arena, (Text){value, (size_t)(stop - value)}, true),
        };
        at = stop + 1;
    }
}

static Text query_value(const Query *query, Text name) {
    for (int i = 0; i < query->count; i++)
        if (same(query->fields[i].name, name)) return query->fields[i].value;
    return (Text){"", 0};
}

// ------------------------------------------------------------- HTTP response

static Text reason(int status) {
    switch (status) {
    case 200: return TEXT("200 OK");
    case 400: return TEXT("400 Bad Request");
    case 401: return TEXT("401 Unauthorized");
    case 404: return TEXT("404 Not Found");
    case 413: return TEXT("413 Content Too Large");
    case 422: return TEXT("422 Unprocessable Content");
    case 431: return TEXT("431 Request Header Fields Too Large");
    case 501: return TEXT("501 Not Implemented");
    case 505: return TEXT("505 HTTP Version Not Supported");
    default: return TEXT("500 Internal Server Error");
    }
}

static void respond(Buffer *out, int status, Text type, Text body, bool close) {
    append(out, TEXT("HTTP/1.1 "));
    append(out, reason(status));
    append(out, TEXT("\r\nContent-Type: "));
    append(out, type);
    append(out, close ? TEXT("\r\nConnection: close\r\nContent-Length: ")
                      : TEXT("\r\nConnection: keep-alive\r\nContent-Length: "));
    append_integer(out, (int64_t)body.size);
    append(out, TEXT("\r\n\r\n"));
    append(out, body);
}

static void respond_text(Request *request, int status, Text body) {
    respond(request->out, status, TEXT("text/plain; charset=utf-8"), body, request->close);
}

static void respond_joined(Request *request, const Text *parts, int count) {
    size_t size = (size_t)count;
    for (int i = 0; i < count; i++) size += parts[i].size;
    char *body = allocate(request->arena, size), *at = body;
    for (int i = 0; i < count; i++) {
        memcpy(at, parts[i].data, parts[i].size);
        at += parts[i].size;
        *at++ = i + 1 < count ? ':' : '\n';
    }
    respond_text(request, 200, (Text){body, size});
}

// ---------------------------------------------------------------------- JSON

typedef struct {
    const char *at, *end;
    Arena *arena;
    int depth;
} Json;

static void skip_space(Json *json) {
    while (json->at < json->end &&
           (*json->at == ' ' || *json->at == '\n' || *json->at == '\r' || *json->at == '\t')) json->at++;
}

static bool take(Json *json, char byte) {
    skip_space(json);
    if (json->at == json->end || *json->at != byte) return false;
    json->at++;
    return true;
}

static bool take_word(Json *json, Text word) {
    if ((size_t)(json->end - json->at) < word.size || memcmp(json->at, word.data, word.size)) return false;
    json->at += word.size;
    return true;
}

// Bytes in the valid UTF-8 sequence at `at`, or 0.
static int utf8_size(const unsigned char *at, const unsigned char *end) {
    long left = end - at;
    if (at[0] < 0x80) return 1;
    if (at[0] >= 0xC2 && at[0] <= 0xDF) return left > 1 && (at[1] & 0xC0) == 0x80 ? 2 : 0;
    if (at[0] >= 0xE0 && at[0] <= 0xEF) {
        if (left < 3 || (at[1] & 0xC0) != 0x80 || (at[2] & 0xC0) != 0x80) return 0;
        if ((at[0] == 0xE0 && at[1] < 0xA0) || (at[0] == 0xED && at[1] > 0x9F)) return 0;
        return 3;
    }
    if (at[0] >= 0xF0 && at[0] <= 0xF4) {
        if (left < 4 || (at[1] & 0xC0) != 0x80 || (at[2] & 0xC0) != 0x80 || (at[3] & 0xC0) != 0x80) return 0;
        if ((at[0] == 0xF0 && at[1] < 0x90) || (at[0] == 0xF4 && at[1] > 0x8F)) return 0;
        return 4;
    }
    return 0;
}

static bool read_hex4(Json *json, unsigned *value) {
    if (json->end - json->at < 4) return false;
    *value = 0;
    for (int i = 0; i < 4; i++) {
        int digit = hex(*json->at++);
        if (digit < 0) return false;
        *value = *value * 16 + (unsigned)digit;
    }
    return true;
}

static char *write_utf8(char *out, unsigned code) {
    if (code < 0x80) *out++ = (char)code;
    else if (code < 0x800) {
        *out++ = (char)(0xC0 | code >> 6);
        *out++ = (char)(0x80 | (code & 63));
    } else if (code < 0x10000) {
        *out++ = (char)(0xE0 | code >> 12);
        *out++ = (char)(0x80 | (code >> 6 & 63));
        *out++ = (char)(0x80 | (code & 63));
    } else {
        *out++ = (char)(0xF0 | code >> 18);
        *out++ = (char)(0x80 | (code >> 12 & 63));
        *out++ = (char)(0x80 | (code >> 6 & 63));
        *out++ = (char)(0x80 | (code & 63));
    }
    return out;
}

// Skips ASCII bytes that JSON strings hold unescaped, eight at a time.
static const char *skip_plain(const char *at, const char *end) {
    const uint64_t ones = 0x0101010101010101u, high = 0x8080808080808080u;
    while (end - at >= 8) {
        uint64_t word;
        memcpy(&word, at, 8);
        uint64_t quote = word ^ ones * '"', slash = word ^ ones * '\\';
        if ((word | (word - ones * 32) | (quote - ones) | (slash - ones)) & high) break;
        at += 8;
    }
    while (at < end && (unsigned char)*at >= 32 && (unsigned char)*at < 128 && *at != '"' && *at != '\\') at++;
    return at;
}

// Strings without escapes borrow the request body; others are decoded.
static bool read_string(Json *json, Text *result) {
    if (!take(json, '"')) return false;
    const char *begin = json->at;
    char *copy = NULL, *out = NULL;
    while (json->at < json->end) {
        const char *run = json->at;
        json->at = skip_plain(run, json->end);
        if (copy) {
            memcpy(out, run, (size_t)(json->at - run));
            out += json->at - run;
        }
        if (json->at == json->end) return false;
        unsigned char byte = (unsigned char)*json->at;
        if (byte == '"') {
            *result = copy ? (Text){copy, (size_t)(out - copy)} : (Text){begin, (size_t)(json->at - begin)};
            json->at++;
            return true;
        }
        if (byte < 32) return false;
        if (byte != '\\') {
            int size = utf8_size((const unsigned char *)json->at, (const unsigned char *)json->end);
            if (!size) return false;
            if (copy) {
                memcpy(out, json->at, (size_t)size);
                out += size;
            }
            json->at += size;
            continue;
        }
        if (!copy) {
            // Decoding never makes a string longer, so the raw length is enough.
            const char *close = json->at;
            while (close < json->end && *close != '"') close += *close == '\\' ? 2 : 1;
            if (close >= json->end) return false;
            copy = allocate(json->arena, (size_t)(close - begin));
            out = copy + (json->at - begin);
            memcpy(copy, begin, (size_t)(json->at - begin));
        }
        if (++json->at == json->end) return false;
        switch (*json->at++) {
        case '"': *out++ = '"'; break;
        case '\\': *out++ = '\\'; break;
        case '/': *out++ = '/'; break;
        case 'b': *out++ = '\b'; break;
        case 'f': *out++ = '\f'; break;
        case 'n': *out++ = '\n'; break;
        case 'r': *out++ = '\r'; break;
        case 't': *out++ = '\t'; break;
        case 'u': {
            unsigned code, low;
            if (!read_hex4(json, &code) || (code >= 0xDC00 && code <= 0xDFFF)) return false;
            if (code >= 0xD800 && code <= 0xDBFF) {
                if (!take_word(json, TEXT("\\u")) || !read_hex4(json, &low) || low < 0xDC00 || low > 0xDFFF) return false;
                code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
            }
            out = write_utf8(out, code);
            break;
        }
        default: return false;
        }
    }
    return false;
}

static bool read_digits(Json *json) {
    const char *begin = json->at;
    while (json->at < json->end && *json->at >= '0' && *json->at <= '9') json->at++;
    return json->at > begin;
}

static bool read_integer(Json *json, int64_t *result) {
    skip_space(json);
    bool negative = json->at < json->end && *json->at == '-';
    if (negative) json->at++;
    const char *begin = json->at;
    if (!read_digits(json) || (*begin == '0' && json->at - begin > 1)) return false;
    if (json->at < json->end && (*json->at == '.' || *json->at == 'e' || *json->at == 'E')) return false;
    int64_t value = 0;
    for (const char *at = begin; at < json->at; at++) {
        int digit = *at - '0';
        if (__builtin_mul_overflow(value, 10, &value) ||
            __builtin_add_overflow(value, negative ? -digit : digit, &value)) return false;
    }
    *result = value;
    return true;
}

static bool read_boolean(Json *json, bool *result) {
    skip_space(json);
    *result = take_word(json, TEXT("true"));
    return *result || take_word(json, TEXT("false"));
}

static bool skip_value(Json *json) {
    skip_space(json);
    if (json->at == json->end) return false;
    char first = *json->at;
    Text ignored;
    if (first == '"') return read_string(json, &ignored);
    if (first == '{' || first == '[') {
        char close = first == '{' ? '}' : ']';
        if (++json->depth > 64) return false;
        json->at++;
        if (!take(json, close)) {
            do {
                if (first == '{' && (!read_string(json, &ignored) || !take(json, ':'))) return false;
                if (!skip_value(json)) return false;
            } while (take(json, ','));
            if (!take(json, close)) return false;
        }
        json->depth--;
        return true;
    }
    if (first == 't') return take_word(json, TEXT("true"));
    if (first == 'f') return take_word(json, TEXT("false"));
    if (first == 'n') return take_word(json, TEXT("null"));
    if (first == '-') json->at++;
    const char *begin = json->at;
    if (!read_digits(json) || (*begin == '0' && json->at - begin > 1)) return false;
    if (json->at < json->end && *json->at == '.') {
        json->at++;
        if (!read_digits(json)) return false;
    }
    if (json->at < json->end && (*json->at == 'e' || *json->at == 'E')) {
        json->at++;
        if (json->at < json->end && (*json->at == '+' || *json->at == '-')) json->at++;
        if (!read_digits(json)) return false;
    }
    return true;
}

static void write_string(Buffer *out, Text text) {
    static const char digits[] = "0123456789abcdef";
    append_byte(out, '"');
    size_t begin = 0;
    for (size_t i = 0; i < text.size; i++) {
        i = (size_t)(skip_plain(text.data + i, text.data + text.size) - text.data);
        if (i == text.size) break;
        unsigned char byte = (unsigned char)text.data[i];
        if (byte >= 32 && byte != '"' && byte != '\\') continue;
        append(out, (Text){text.data + begin, i - begin});
        begin = i + 1;
        switch (byte) {
        case '"': append(out, TEXT("\\\"")); break;
        case '\\': append(out, TEXT("\\\\")); break;
        case '\b': append(out, TEXT("\\b")); break;
        case '\f': append(out, TEXT("\\f")); break;
        case '\n': append(out, TEXT("\\n")); break;
        case '\r': append(out, TEXT("\\r")); break;
        case '\t': append(out, TEXT("\\t")); break;
        default: {
            char escape[6] = {'\\', 'u', '0', '0', digits[byte >> 4], digits[byte & 15]};
            append(out, (Text){escape, 6});
        }
        }
    }
    append(out, (Text){text.data + begin, text.size - begin});
    append_byte(out, '"');
}

typedef struct {
    Text sku;
    int64_t qty, price;
} Item;

typedef struct {
    int64_t id;
    Text name, *roles;
    size_t role_count;
} User;

typedef struct {
    Text request_id, note;
    User user;
    Item *items;
    size_t item_count;
    bool active;
} Order;

static void *grow(Arena *arena, void *old, size_t count, size_t *capacity, size_t element) {
    if (count < *capacity) return old;
    *capacity = *capacity ? *capacity * 2 : 8;
    void *result = allocate(arena, *capacity * element);
    if (count) memcpy(result, old, count * element);
    return result;
}

// Reads an object's fields in any order. READ_FIELD handles the member named
// `name`, sets its bit in `seen`, and unknown members are checked and skipped.
#define READ_OBJECT(json, required, ...)                                      \
    do {                                                                      \
        unsigned seen = 0;                                                    \
        if (!take(json, '{')) return false;                                   \
        if (!take(json, '}')) {                                               \
            do {                                                              \
                Text name;                                                    \
                if (!read_string(json, &name) || !take(json, ':')) return false; \
                __VA_ARGS__                                                   \
                else if (!skip_value(json)) return false;                     \
            } while (take(json, ','));                                        \
            if (!take(json, '}')) return false;                               \
        }                                                                     \
        return seen == (required);                                            \
    } while (0)
#define READ_FIELD(bit, field, read) \
    if (same(name, TEXT(field))) {   \
        if (seen & (bit) || !(read)) return false; \
        seen |= (bit);               \
    }

static bool read_item(Json *json, Item *item) {
    READ_OBJECT(json, 7,
        READ_FIELD(1, "sku", read_string(json, &item->sku))
        else READ_FIELD(2, "qty", read_integer(json, &item->qty))
        else READ_FIELD(4, "price", read_integer(json, &item->price)));
}

static bool read_items(Json *json, Order *order) {
    size_t capacity = 0;
    if (!take(json, '[')) return false;
    if (take(json, ']')) return true;
    do {
        order->items = grow(json->arena, order->items, order->item_count, &capacity, sizeof(Item));
        if (!read_item(json, &order->items[order->item_count++])) return false;
    } while (take(json, ','));
    return take(json, ']');
}

static bool read_roles(Json *json, User *user) {
    size_t capacity = 0;
    if (!take(json, '[')) return false;
    if (take(json, ']')) return true;
    do {
        user->roles = grow(json->arena, user->roles, user->role_count, &capacity, sizeof(Text));
        if (!read_string(json, &user->roles[user->role_count++])) return false;
    } while (take(json, ','));
    return take(json, ']');
}

static bool read_user(Json *json, User *user) {
    READ_OBJECT(json, 7,
        READ_FIELD(1, "id", read_integer(json, &user->id))
        else READ_FIELD(2, "name", read_string(json, &user->name))
        else READ_FIELD(4, "roles", read_roles(json, user)));
}

static bool read_order(Json *json, Order *order) {
    READ_OBJECT(json, 31,
        READ_FIELD(1, "request_id", read_string(json, &order->request_id))
        else READ_FIELD(2, "user", read_user(json, &order->user))
        else READ_FIELD(4, "items", read_items(json, order))
        else READ_FIELD(8, "active", read_boolean(json, &order->active))
        else READ_FIELD(16, "note", read_string(json, &order->note)));
}

// ------------------------------------------------------------------ handlers

typedef void Handler(Request *);

static void plaintext(Request *request) { respond_text(request, 200, TEXT("hello, world!\n")); }
static void decoy(Request *request) { respond_text(request, 200, TEXT("decoy\n")); }
static void fanout_target(Request *request) { respond_text(request, 200, TEXT("fanout-target\n")); }

static void parameters(Request *request) {
    Query query;
    parse_query(request, &query);
    respond_joined(request, (Text[]){request->params[0], request->params[1],
                                     query_value(&query, TEXT("filter"))}, 3);
}

static void route_tail(Request *request) {
    Query query;
    parse_query(request, &query);
    respond_joined(request, (Text[]){request->params[0], request->params[1],
                                     query_value(&query, TEXT("expand"))}, 3);
}

static void parameters_16(Request *request) {
    Query query;
    parse_query(request, &query);
    Text parts[16];
    char name[2] = {'q', '0'};
    for (int i = 0; i < 8; i++) {
        parts[i] = request->params[i];
        name[1] = (char)('0' + i);
        parts[8 + i] = query_value(&query, (Text){name, 2});
    }
    respond_joined(request, parts, 16);
}

static void headers_32(Request *request) {
    respond_joined(request, (Text[]){
        header(request, TEXT("x-bench-00")), header(request, TEXT("x-bench-07")),
        header(request, TEXT("x-bench-15")), header(request, TEXT("x-bench-23")),
        header(request, TEXT("x-bench-31"))}, 5);
}

static void query_32(Request *request) {
    Query query;
    parse_query(request, &query);
    respond_joined(request, (Text[]){
        query_value(&query, TEXT("field-00")), query_value(&query, TEXT("field-07")),
        query_value(&query, TEXT("field-13")), query_value(&query, TEXT("field-19")),
        query_value(&query, TEXT("field-25")), query_value(&query, TEXT("field-27")),
        query_value(&query, TEXT("field-29")), query_value(&query, TEXT("field-31"))}, 8);
}

static void context(Request *request) {
    if (!same(header(request, TEXT("Authorization")), TEXT("Bearer benchmark-token"))) {
        respond_text(request, 401, TEXT("unauthorized\n"));
        return;
    }
    struct { Text id, name, tier; } user = {TEXT("user-7"), TEXT("Andre"), TEXT("gold")};
    respond_joined(request, (Text[]){user.id, user.name, user.tier}, 3);
}

static void echo_body(Request *request) {
    respond(request->out, 200, TEXT("application/octet-stream"), request->body, request->close);
}

static void json_nested(Request *request) {
    Json json = {request->body.data, request->body.data + request->body.size, request->arena, 0};
    Order order = {0};
    bool valid = read_order(&json, &order);
    skip_space(&json);
    int64_t total = 0, line;
    for (size_t i = 0; valid && i < order.item_count; i++)
        valid = !__builtin_mul_overflow(order.items[i].qty, order.items[i].price, &line) &&
                !__builtin_add_overflow(total, line, &total);
    if (!valid || json.at != json.end) {
        respond_text(request, 422, TEXT("invalid order\n"));
        return;
    }
    static _Thread_local Buffer body;
    body.size = 0;
    append(&body, TEXT("{\"active\":"));
    append(&body, order.active ? TEXT("true") : TEXT("false"));
    append(&body, TEXT(",\"item_count\":"));
    append_integer(&body, (int64_t)order.item_count);
    append(&body, TEXT(",\"primary_role\":"));
    write_string(&body, order.user.role_count ? order.user.roles[0] : TEXT(""));
    append(&body, TEXT(",\"request_id\":"));
    write_string(&body, order.request_id);
    append(&body, TEXT(",\"total\":"));
    append_integer(&body, total);
    append(&body, TEXT(",\"user\":"));
    write_string(&body, order.user.name);
    append_byte(&body, '}');
    respond(request->out, 200, TEXT("application/json"), (Text){body.data, body.size}, request->close);
}

// ------------------------------------------------------------------- routing

// Literal paths go in a hash table; paths with ":name" segments are matched in
// the order they were added. Built before the workers start, then read-only.
typedef struct {
    Text method, path;
    Handler *handler;
} Route;

enum { ROUTE_SLOTS = 4096 };
static Route literals[ROUTE_SLOTS], patterns[16];
static int pattern_count;

static size_t route_hash(Text method, Text path) {
    uint64_t hash = 14695981039346656037u ^ (unsigned char)method.data[0];
    for (size_t i = 0; i < path.size; i++) hash = (hash ^ (unsigned char)path.data[i]) * 1099511628211u;
    return (size_t)(hash ^ hash >> 32) % ROUTE_SLOTS;
}

static void add_route(Text method, const char *path, Handler *handler) {
    char *copy = strdup(path);
    if (!copy) die("strdup");
    Route route = {method, {copy, strlen(copy)}, handler};
    if (strchr(path, ':')) {
        patterns[pattern_count++] = route;
        return;
    }
    size_t slot = route_hash(method, route.path);
    while (literals[slot].handler) slot = (slot + 1) % ROUTE_SLOTS;
    literals[slot] = route;
}

static bool match_pattern(const Route *route, Request *request) {
    const char *want = route->path.data, *want_end = want + route->path.size;
    const char *at = request->path.data, *end = at + request->path.size;
    int count = 0;
    while (want < want_end && at < end) {
        if (*want != ':') {
            if (*want++ != *at++) return false;
            continue;
        }
        const char *stop = memchr(at, '/', (size_t)(end - at));
        if (!stop) stop = end;
        if (stop == at) return false;
        request->params[count++] = (Text){at, (size_t)(stop - at)};
        at = stop;
        while (want < want_end && *want != '/') want++;
    }
    if (want != want_end || at != end) return false;
    for (int i = 0; i < count; i++)
        request->params[i] = decode_component(request->arena, request->params[i], false);
    request->param_count = count;
    return true;
}

static void dispatch(Request *request) {
    size_t slot = route_hash(request->method, request->path);
    for (; literals[slot].handler; slot = (slot + 1) % ROUTE_SLOTS)
        if (same(literals[slot].path, request->path) && same(literals[slot].method, request->method)) {
            literals[slot].handler(request);
            return;
        }
    for (int i = 0; i < pattern_count; i++)
        if (same(patterns[i].method, request->method) && match_pattern(&patterns[i], request)) {
            patterns[i].handler(request);
            return;
        }
    respond_text(request, 404, TEXT("not found\n"));
}

static void add_routes(const char *scenario) {
    char path[64];
    add_route(TEXT("GET"), "/plaintext", plaintext);
    add_route(TEXT("GET"), "/accounts/:account/items/:item", parameters);
    add_route(TEXT("GET"), "/p/:p0/s1/:p1/s2/:p2/s3/:p3/s4/:p4/s5/:p5/s6/:p6/s7/:p7", parameters_16);
    add_route(TEXT("GET"), "/headers-32", headers_32);
    add_route(TEXT("GET"), "/query-32", query_32);
    add_route(TEXT("GET"), "/context", context);
    add_route(TEXT("POST"), "/body", echo_body);
    add_route(TEXT("POST"), "/json-nested", json_nested);
    if (!strcmp(scenario, "route-tail-128")) {
        for (int i = 0; i < 128; i++) {
            snprintf(path, sizeof path, "/ridiculous/decoy-%d", i);
            add_route(TEXT("GET"), path, decoy);
        }
        add_route(TEXT("GET"), "/ridiculous/:account/orders/:order", route_tail);
    }
    if (!strcmp(scenario, "route-fanout-1024")) {
        for (int i = 0; i < 1024; i++) {
            snprintf(path, sizeof path, "/fanout/decoy-%d", i);
            add_route(TEXT("GET"), path, decoy);
        }
        add_route(TEXT("GET"), "/fanout/target", fanout_target);
    }
}

// -------------------------------------------------------------- connections

typedef struct {
    int socket;
    Buffer in, out;
    size_t sent;
    bool closing, waiting_to_write;
} Connection;

typedef struct {
    int listener, poll;
    Arena arena;
} Worker;

static void drop(Connection *connection) {
    close(connection->socket);
    free(connection->in.data);
    free(connection->out.data);
    free(connection);
}

// Sends what is buffered. Returns false when the connection must be dropped.
static bool flush(Worker *worker, Connection *connection) {
    while (connection->sent < connection->out.size) {
        ssize_t count = send(connection->socket, connection->out.data + connection->sent,
                             connection->out.size - connection->sent, MSG_NOSIGNAL);
        if (count > 0) {
            connection->sent += (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!connection->waiting_to_write) {
                struct epoll_event event = {.events = EPOLLOUT, .data.ptr = connection};
                if (epoll_ctl(worker->poll, EPOLL_CTL_MOD, connection->socket, &event)) return false;
                connection->waiting_to_write = true;
            }
            return true;
        }
        return false;
    }
    connection->sent = connection->out.size = 0;
    if (connection->closing) return false;
    if (connection->waiting_to_write) {
        struct epoll_event event = {.events = EPOLLIN, .data.ptr = connection};
        if (epoll_ctl(worker->poll, EPOLL_CTL_MOD, connection->socket, &event)) return false;
        connection->waiting_to_write = false;
    }
    return true;
}

// Answers every complete request in the input buffer.
static void answer(Worker *worker, Connection *connection) {
    size_t used = 0;
    while (used < connection->in.size && !connection->closing) {
        Request request;
        request.arena = &worker->arena;
        request.out = &connection->out;
        long size = parse_request(connection->in.data + used, connection->in.size - used, &request);
        if (size == 0) break;
        if (size < 0) {
            respond(&connection->out, (int)-size, TEXT("text/plain; charset=utf-8"), TEXT("bad request\n"), true);
            connection->closing = true;
            break;
        }
        dispatch(&request);
        reset(&worker->arena);
        connection->closing = request.close;
        used += (size_t)size;
    }
    if (used) {
        memmove(connection->in.data, connection->in.data + used, connection->in.size - used);
        connection->in.size -= used;
    }
}

static bool receive(Worker *worker, Connection *connection) {
    reserve(&connection->in, READ_CHUNK);
    ssize_t count = recv(connection->socket, connection->in.data + connection->in.size,
                         connection->in.capacity - connection->in.size, 0);
    if (count == 0) return false;
    if (count < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    connection->in.size += (size_t)count;
    answer(worker, connection);
    return flush(worker, connection);
}

static void accept_connections(Worker *worker) {
    for (;;) {
        int socket = accept4(worker->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (socket < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            return;
        }
        int on = 1;
        setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        Connection *connection = calloc(1, sizeof *connection);
        if (!connection) die("calloc");
        connection->socket = socket;
        struct epoll_event event = {.events = EPOLLIN, .data.ptr = connection};
        if (epoll_ctl(worker->poll, EPOLL_CTL_ADD, socket, &event)) drop(connection);
    }
}

static void *serve(void *argument) {
    Worker *worker = argument;
    struct epoll_event events[MAX_EVENTS];
    for (;;) {
        int count = epoll_wait(worker->poll, events, MAX_EVENTS, -1);
        if (count < 0 && errno != EINTR) die("epoll_wait");
        for (int i = 0; i < count; i++) {
            Connection *connection = events[i].data.ptr;
            if (!connection) {
                accept_connections(worker);
                continue;
            }
            bool keep = events[i].events & EPOLLIN ? receive(worker, connection)
                      : events[i].events & EPOLLOUT ? flush(worker, connection) : false;
            // Requests already buffered may have waited for the output to drain.
            if (keep && events[i].events & EPOLLOUT && !connection->waiting_to_write && connection->in.size) {
                answer(worker, connection);
                keep = flush(worker, connection);
            }
            if (!keep) drop(connection);
        }
    }
    return NULL;
}

static int listen_on(uint16_t port) {
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) die("socket");
    int on = 1;
    struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) ||
        setsockopt(listener, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on) ||
        bind(listener, (struct sockaddr *)&address, sizeof address) || listen(listener, 1024)) die("listen");
    return listener;
}

int main(int count, char **arguments) {
    int port = count > 1 ? atoi(arguments[1]) : 18080;
    int workers = count > 2 ? atoi(arguments[2]) : 1;
    if (port < 1 || port > 65535 || workers < 1 || workers > 1024) {
        fprintf(stderr, "usage: c-server PORT [WORKERS]\n");
        return 2;
    }
    const char *scenario = getenv("ABLA_COMPARE_SCENARIO");
    signal(SIGPIPE, SIG_IGN);
    prepare_token_bytes();
    add_routes(scenario ? scenario : "");
    Worker *all = calloc((size_t)workers, sizeof *all);
    if (!all) die("calloc");
    for (int i = 0; i < workers; i++) {
        all[i].listener = listen_on((uint16_t)port);
        all[i].poll = epoll_create1(EPOLL_CLOEXEC);
        struct epoll_event event = {.events = EPOLLIN, .data.ptr = NULL};
        if (all[i].poll < 0 || epoll_ctl(all[i].poll, EPOLL_CTL_ADD, all[i].listener, &event)) die("epoll");
    }
    for (int i = 1; i < workers; i++) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, serve, &all[i])) die("pthread_create");
    }
    serve(&all[0]);
}
