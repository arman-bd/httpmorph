/**
 * compression.c - Content decompression
 */

#include "internal/compression.h"
#include "buffer_pool.h"
#include <zlib.h>

/* Cap decompressed response bodies to match HTTP/1.1's 100 MiB body limit. */
#define HTTPMORPH_MAX_DECOMPRESSED_SIZE (100UL * 1024UL * 1024UL)

static void release_decompressed_buffer(httpmorph_response_t *response,
                                        uint8_t *buf, size_t actual_size) {
    if (!buf) {
        return;
    }
    if (response && response->_buffer_pool) {
        buffer_pool_put((httpmorph_buffer_pool_t*)response->_buffer_pool,
                        buf, actual_size);
    } else {
        free(buf);
    }
}

/**
 * Internal helper to decompress data using zlib
 */
static int decompress_zlib(httpmorph_response_t *response, int windowBits) {
    if (!response || !response->body) {
        return -1;
    }
    if (response->body_len == 0) {
        return 0;
    }

    /* Allocate decompressed buffer (assume 10x compression ratio, capped) */
    size_t decompressed_capacity = (response->body_len > HTTPMORPH_MAX_DECOMPRESSED_SIZE / 10)
        ? HTTPMORPH_MAX_DECOMPRESSED_SIZE
        : response->body_len * 10;
    if (decompressed_capacity < 16384) decompressed_capacity = 16384;

    /* Get buffer from pool if available, otherwise malloc */
    uint8_t *decompressed = NULL;
    size_t decompressed_actual_size = 0;
    if (response->_buffer_pool) {
        decompressed = buffer_pool_get((httpmorph_buffer_pool_t*)response->_buffer_pool,
                                      decompressed_capacity, &decompressed_actual_size);
    } else {
        decompressed = malloc(decompressed_capacity);
        decompressed_actual_size = decompressed_capacity;
    }

    if (!decompressed) {
        return -1;
    }

    /* Initialize zlib */
    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    stream.next_in = response->body;
    stream.avail_in = (uInt)response->body_len;
    stream.next_out = decompressed;
    stream.avail_out = (uInt)decompressed_capacity;

    int ret = inflateInit2(&stream, windowBits);
    if (ret != Z_OK) {
        release_decompressed_buffer(response, decompressed, decompressed_actual_size);
        return -1;
    }

    /* Decompress */
    ret = inflate(&stream, Z_FINISH);

    /* Handle need for more output space */
    while (ret == Z_BUF_ERROR || ret == Z_OK) {
        /*
         * If zlib left unused output space, it cannot make further progress
         * (e.g. truncated or corrupt input with avail_in == 0). Growing the
         * output buffer would loop until OOM.
         */
        if (stream.avail_out > 0) {
            break;
        }

        /* Enforce hard ceiling to prevent decompression bombs and uInt overflow */
        if (decompressed_capacity >= HTTPMORPH_MAX_DECOMPRESSED_SIZE) {
            break;
        }

        size_t new_capacity = decompressed_capacity * 2;
        if (new_capacity > HTTPMORPH_MAX_DECOMPRESSED_SIZE) {
            new_capacity = HTTPMORPH_MAX_DECOMPRESSED_SIZE;
        }

        size_t new_actual_size = 0;
        uint8_t *new_decompressed = NULL;

        /* Get new buffer from pool if available */
        if (response->_buffer_pool) {
            new_decompressed = buffer_pool_get((httpmorph_buffer_pool_t*)response->_buffer_pool,
                                              new_capacity, &new_actual_size);
            if (new_decompressed) {
                /* Copy only bytes actually written by zlib */
                memcpy(new_decompressed, decompressed, stream.total_out);
                /* Return old buffer to pool */
                buffer_pool_put((httpmorph_buffer_pool_t*)response->_buffer_pool,
                              decompressed, decompressed_actual_size);
            }
        } else {
            new_decompressed = realloc(decompressed, new_capacity);
            new_actual_size = new_capacity;
        }

        if (!new_decompressed) {
            inflateEnd(&stream);
            release_decompressed_buffer(response, decompressed, decompressed_actual_size);
            return -1;
        }

        decompressed = new_decompressed;
        decompressed_actual_size = new_actual_size;
        stream.next_out = decompressed + stream.total_out;
        stream.avail_out = (uInt)(new_capacity - stream.total_out);
        decompressed_capacity = new_capacity;

        ret = inflate(&stream, Z_FINISH);
    }

    if (ret != Z_STREAM_END) {
        inflateEnd(&stream);
        release_decompressed_buffer(response, decompressed, decompressed_actual_size);
        return -1;
    }

    size_t decompressed_size = stream.total_out;
    inflateEnd(&stream);

    /* Replace compressed body with decompressed */
    release_decompressed_buffer(response, response->body, response->_body_actual_size);

    response->body = decompressed;
    response->body_len = decompressed_size;
    response->body_capacity = decompressed_capacity;
    response->_body_actual_size = decompressed_actual_size;  /* Update actual size (from pool or malloc) */

    return 0;
}

/**
 * Decompress gzip-compressed response body
 */
int httpmorph_decompress_gzip(httpmorph_response_t *response) {
    if (!response || !response->body) {
        return -1;
    }
    if (response->body_len == 0) {
        return 0;
    }

    /* Check if body is gzip-compressed (starts with 0x1f 0x8b) */
    if (response->body_len < 2 ||
        response->body[0] != 0x1f ||
        response->body[1] != 0x8b) {
        return 0;  /* Not gzipped, nothing to do */
    }

    /* Use inflateInit2 with windowBits=15+16 for gzip */
    return decompress_zlib(response, 15 + 16);
}

/**
 * Decompress deflate-compressed response body
 */
int httpmorph_decompress_deflate(httpmorph_response_t *response) {
    if (!response || !response->body) {
        return -1;
    }
    if (response->body_len == 0) {
        return 0;
    }

    /* Try raw deflate first (windowBits=-15) */
    int ret = decompress_zlib(response, -15);
    if (ret != 0) {
        /* Try zlib-wrapped deflate (windowBits=15) */
        ret = decompress_zlib(response, 15);
    }

    return ret;
}

/**
 * Automatically decompress response body based on Content-Encoding header
 */
int httpmorph_auto_decompress(httpmorph_response_t *response) {
    if (!response) {
        return -1;
    }

    /* Get Content-Encoding header */
    const char *encoding = httpmorph_response_get_header(response, "Content-Encoding");
    if (!encoding) {
        return 0;  /* No encoding, nothing to do */
    }

    /* Handle gzip */
    if (strcasecmp(encoding, "gzip") == 0) {
        return httpmorph_decompress_gzip(response);
    }

    /* Handle deflate */
    if (strcasecmp(encoding, "deflate") == 0) {
        return httpmorph_decompress_deflate(response);
    }

    /* Handle identity (no compression) */
    if (strcasecmp(encoding, "identity") == 0) {
        return 0;
    }

    /* Unknown encoding - leave as-is */
    return 0;
}
