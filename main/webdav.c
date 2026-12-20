#include "webdav.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_log.h"
#include "network.h"
#include "storage.h"

#define WEBDAV_PATH_SIZE 512
#define WEBDAV_BUFFER_SIZE 4096
#define WEBDAV_LOCK_TOKEN "opaquelocktoken:esp32-usb-wifi-drive"

static const char *kTag = "webdav";
static bool s_storage_enabled;

static esp_err_t send_status(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(request, message);
}

static esp_err_t drain_body(httpd_req_t *request)
{
    char buffer[256];
    size_t remaining = request->content_len;
    while (remaining > 0) {
        size_t size = remaining > sizeof(buffer) ? sizeof(buffer) : remaining;
        int received = httpd_req_recv(request, buffer, size);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            return ESP_FAIL;
        }
        remaining -= received;
    }
    return ESP_OK;
}

static esp_err_t decode_path(const char *input, char *output, size_t output_size)
{
    if (strncmp(input, "http://", 7) == 0 || strncmp(input, "https://", 8) == 0) {
        const char *authority = strstr(input, "://") + 3;
        input = strchr(authority, '/');
        if (!input) {
            input = "/";
        }
    }

    char decoded[WEBDAV_PATH_SIZE];
    size_t length = 0;
    while (*input && *input != '?' && *input != '#') {
        unsigned char c = *input++;
        if (c == '%') {
            if (!isxdigit((unsigned char)input[0]) || !isxdigit((unsigned char)input[1])) {
                return ESP_ERR_INVALID_ARG;
            }
            char hex[3] = {input[0], input[1], '\0'};
            c = strtoul(hex, NULL, 16);
            input += 2;
        }
        if (c == '\0' || c < 32 || c == '\\') {
            return ESP_ERR_INVALID_ARG;
        }
        if (length + 1 >= sizeof(decoded)) {
            return ESP_ERR_INVALID_SIZE;
        }
        decoded[length++] = c;
    }
    decoded[length] = '\0';

    size_t output_length = 0;
    output[output_length++] = '/';
    const char *cursor = decoded;
    while (*cursor) {
        while (*cursor == '/') {
            ++cursor;
        }
        const char *end = strchr(cursor, '/');
        size_t segment_length = end ? (size_t)(end - cursor) : strlen(cursor);
        if (segment_length == 0) {
            break;
        }
        if ((segment_length == 1 && cursor[0] == '.') ||
            (segment_length == 2 && cursor[0] == '.' && cursor[1] == '.')) {
            return ESP_ERR_INVALID_ARG;
        }
        if (output_length > 1) {
            output[output_length++] = '/';
        }
        if (output_length + segment_length >= output_size) {
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(output + output_length, cursor, segment_length);
        output_length += segment_length;
        output[output_length] = '\0';
        cursor += segment_length;
    }
    output[output_length] = '\0';
    return ESP_OK;
}

static void filesystem_path(const char *uri, char *path, size_t size)
{
    if (strcmp(uri, "/") == 0) {
        strlcpy(path, STORAGE_BASE_PATH, size);
    } else {
        snprintf(path, size, "%s%s", STORAGE_BASE_PATH, uri);
    }
}

static esp_err_t encode_href(const char *uri, bool directory, char *output, size_t size)
{
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)uri; *p; ++p) {
        char encoded[4];
        const char *text = NULL;
        if (isalnum(*p) || *p == '/' || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            encoded[0] = *p;
            encoded[1] = '\0';
        } else {
            snprintf(encoded, sizeof(encoded), "%%%02X", *p);
        }
        text = encoded;
        size_t length = strlen(text);
        if (used + length + 1 >= size) {
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(output + used, text, length);
        used += length;
        output[used] = '\0';
    }
    if (directory && strcmp(uri, "/") != 0) {
        if (used + 2 >= size) {
            return ESP_ERR_INVALID_SIZE;
        }
        output[used++] = '/';
        output[used] = '\0';
    }
    return ESP_OK;
}

static esp_err_t send_xml_escaped(httpd_req_t *request, const char *text)
{
    char buffer[256];
    size_t used = 0;
    for (const char *p = text; *p; ++p) {
        const char *entity = NULL;
        if (*p == '&') entity = "&amp;";
        if (*p == '<') entity = "&lt;";
        if (*p == '>') entity = "&gt;";
        if (*p == '"') entity = "&quot;";
        if (*p == '\'') entity = "&apos;";
        if (entity) {
            if (used) {
                buffer[used] = '\0';
                ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, buffer), kTag, "XML send");
                used = 0;
            }
            ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, entity), kTag, "XML send");
        } else {
            if (used + 1 >= sizeof(buffer)) {
                buffer[used] = '\0';
                ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, buffer), kTag, "XML send");
                used = 0;
            }
            buffer[used++] = *p;
        }
    }
    if (used) {
        buffer[used] = '\0';
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, buffer), kTag, "XML send");
    }
    return ESP_OK;
}

static void format_times(time_t value, char *http_time, size_t http_size,
    char *iso_time, size_t iso_size)
{
    static const char *weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int64_t seconds = value;
    if (seconds < 0) {
        seconds = 0;
    }
    int64_t days = seconds / 86400;
    int second_of_day = seconds % 86400;
    int64_t shifted = days + 719468;
    int64_t era = shifted / 146097;
    unsigned day_of_era = shifted - era * 146097;
    unsigned year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 -
        day_of_era / 146096) / 365;
    int year = year_of_era + era * 400;
    unsigned day_of_year = day_of_era -
        (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    unsigned month_prime = (5 * day_of_year + 2) / 153;
    unsigned day = day_of_year - (153 * month_prime + 2) / 5 + 1;
    int month = month_prime + (month_prime < 10 ? 3 : -9);
    year += month <= 2;
    int weekday = (days + 4) % 7;
    snprintf(http_time, http_size, "%s, %02u %s %04d %02d:%02d:%02d GMT",
        weekdays[weekday], day, months[month - 1], year,
        second_of_day / 3600, second_of_day / 60 % 60, second_of_day % 60);
    snprintf(iso_time, iso_size, "%04d-%02d-%02dT%02d:%02d:%02dZ", year, month, day,
        second_of_day / 3600, second_of_day / 60 % 60, second_of_day % 60);
}

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} xml_buffer_t;

static esp_err_t xml_reserve(xml_buffer_t *buffer, size_t extra)
{
    if (extra > 262144 || buffer->length + extra > 262144) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t needed = buffer->length + extra + 1;
    if (needed <= buffer->capacity) {
        return ESP_OK;
    }
    size_t capacity = buffer->capacity ? buffer->capacity : 2048;
    while (capacity < needed) {
        capacity *= 2;
    }
    char *data = realloc(buffer->data, capacity);
    if (!data) {
        return ESP_ERR_NO_MEM;
    }
    buffer->data = data;
    buffer->capacity = capacity;
    return ESP_OK;
}

static esp_err_t xml_append(xml_buffer_t *buffer, const char *text)
{
    size_t length = strlen(text);
    esp_err_t err = xml_reserve(buffer, length);
    if (err != ESP_OK) {
        return err;
    }
    memcpy(buffer->data + buffer->length, text, length + 1);
    buffer->length += length;
    return ESP_OK;
}

static esp_err_t xml_append_format(xml_buffer_t *buffer, const char *format, ...)
{
    char local[512];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(local, sizeof(local), format, arguments);
    va_end(arguments);
    if (length < 0) {
        return ESP_FAIL;
    }
    if ((size_t)length < sizeof(local)) {
        return xml_append(buffer, local);
    }
    esp_err_t err = xml_reserve(buffer, length);
    if (err != ESP_OK) {
        return err;
    }
    va_start(arguments, format);
    vsnprintf(buffer->data + buffer->length, length + 1, format, arguments);
    va_end(arguments);
    buffer->length += length;
    return ESP_OK;
}

static esp_err_t xml_append_escaped(xml_buffer_t *buffer, const char *text)
{
    for (const char *p = text; *p; ++p) {
        const char *entity = NULL;
        if (*p == '&') entity = "&amp;";
        if (*p == '<') entity = "&lt;";
        if (*p == '>') entity = "&gt;";
        if (*p == '"') entity = "&quot;";
        if (*p == '\'') entity = "&apos;";
        if (entity) {
            esp_err_t err = xml_append(buffer, entity);
            if (err != ESP_OK) return err;
        } else {
            esp_err_t err = xml_reserve(buffer, 1);
            if (err != ESP_OK) return err;
            buffer->data[buffer->length++] = *p;
            buffer->data[buffer->length] = '\0';
        }
    }
    return ESP_OK;
}

static esp_err_t xml_add_property(xml_buffer_t *buffer, const char *uri,
    const struct stat *info)
{
    char href[WEBDAV_PATH_SIZE * 3];
    esp_err_t err = encode_href(uri, S_ISDIR(info->st_mode), href, sizeof(href));
    if (err != ESP_OK) {
        return err;
    }
    char modified[40];
    char created[40];
    format_times(info->st_mtime, modified, sizeof(modified), created, sizeof(created));
    err = xml_append_format(buffer,
        "<D:response><D:href>%s</D:href><D:propstat><D:prop><D:displayname>",
        href);
    if (err != ESP_OK) return err;
    if (strcmp(uri, "/") == 0) {
        err = xml_append(buffer, "USB WiFi Drive");
    } else {
        const char *name = strrchr(uri, '/');
        err = xml_append_escaped(buffer, name ? name + 1 : uri);
    }
    if (err != ESP_OK) return err;
    err = xml_append_format(buffer,
        "</D:displayname><D:getlastmodified>%s</D:getlastmodified>"
        "<D:creationdate>%s</D:creationdate>", modified, created);
    if (err != ESP_OK) return err;
    if (S_ISDIR(info->st_mode)) {
        uint64_t free_bytes = storage_free_bytes();
        uint64_t capacity = storage_capacity_bytes();
        err = xml_append_format(buffer,
            "<D:resourcetype><D:collection/></D:resourcetype>"
            "<D:quota-available-bytes>%" PRIu64 "</D:quota-available-bytes>"
            "<D:quota-used-bytes>%" PRIu64 "</D:quota-used-bytes>",
            free_bytes, capacity >= free_bytes ? capacity - free_bytes : 0);
    } else {
        err = xml_append_format(buffer,
            "<D:resourcetype/><D:getcontentlength>%llu</D:getcontentlength>"
            "<D:getcontenttype>application/octet-stream</D:getcontenttype>"
            "<D:getetag>\"%llx-%llx\"</D:getetag>",
            (unsigned long long)info->st_size,
            (unsigned long long)info->st_size,
            (unsigned long long)info->st_mtime);
    }
    if (err != ESP_OK) return err;
    return xml_append(buffer,
        "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>");
}

static esp_err_t handle_propfind_buffered(httpd_req_t *request, const char *uri,
    const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        return send_status(request, "404 Not Found", "Resource not found");
    }
    char depth[16] = "1";
    httpd_req_get_hdr_value_str(request, "Depth", depth, sizeof(depth));
    if (strcmp(depth, "infinity") == 0) {
        return send_status(request, "403 Forbidden", "Depth infinity is not supported");
    }
    if (drain_body(request) != ESP_OK) {
        return send_status(request, "400 Bad Request", "Cannot read request body");
    }

    xml_buffer_t xml = {0};
    esp_err_t err = xml_append(&xml,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    if (err == ESP_OK) err = xml_add_property(&xml, uri, &info);
    if (err == ESP_OK && S_ISDIR(info.st_mode) && strcmp(depth, "0") != 0) {
        DIR *directory = opendir(path);
        if (!directory) {
            err = ESP_FAIL;
        } else {
            struct dirent *entry;
            while (err == ESP_OK && (entry = readdir(directory))) {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                    continue;
                }
                char child_uri[WEBDAV_PATH_SIZE];
                char child_path[WEBDAV_PATH_SIZE + 8];
                if (strcmp(uri, "/") == 0) {
                    snprintf(child_uri, sizeof(child_uri), "/%s", entry->d_name);
                } else {
                    snprintf(child_uri, sizeof(child_uri), "%s/%s", uri, entry->d_name);
                }
                filesystem_path(child_uri, child_path, sizeof(child_path));
                struct stat child_info;
                if (stat(child_path, &child_info) == 0) {
                    err = xml_add_property(&xml, child_uri, &child_info);
                }
            }
            closedir(directory);
        }
    }
    if (err == ESP_OK) err = xml_append(&xml, "</D:multistatus>");
    if (err == ESP_OK) {
        httpd_resp_set_status(request, "207 Multi-Status");
        httpd_resp_set_type(request, "application/xml; charset=utf-8");
        err = httpd_resp_send(request, xml.data, xml.length);
    }
    free(xml.data);
    if (err != ESP_OK) {
        return send_status(request, "500 Internal Server Error", "Cannot build PROPFIND response");
    }
    return ESP_OK;
}

static esp_err_t send_directory_html(httpd_req_t *request, const char *uri, const char *path)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request,
        "<!doctype html><meta charset=utf-8><title>USB WiFi Drive</title>"
        "<h1>USB WiFi Drive</h1><p><a href=\"/-config\">Device configuration</a></p>"
        "<pre>"), kTag, "HTML send");
    DIR *directory = opendir(path);
    if (!directory) {
        return ESP_FAIL;
    }
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        char child_uri[WEBDAV_PATH_SIZE];
        snprintf(child_uri, sizeof(child_uri), "%s%s%s", uri,
            strcmp(uri, "/") == 0 ? "" : "/", entry->d_name);
        char href[WEBDAV_PATH_SIZE * 3];
        if (encode_href(child_uri, false, href, sizeof(href)) != ESP_OK) {
            continue;
        }
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, "<a href=\""),
            kTag, "HTML send");
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, href), kTag, "HTML send");
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, "\">"), kTag, "HTML send");
        ESP_RETURN_ON_ERROR(send_xml_escaped(request, entry->d_name), kTag, "HTML send");
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, "</a>\n"), kTag, "HTML send");
    }
    closedir(directory);
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request,
        "</pre><p>Use a WebDAV client to upload, rename, or delete files.</p>"),
        kTag, "HTML send");
    if (strcmp(uri, "/") == 0) {
        char address[16];
        network_ip_address(address, sizeof(address));
        char instructions[320];
        snprintf(instructions, sizeof(instructions),
            "<p>On Windows, run <code>net start WebClient</code> in cmd as Administrator, "
            "then type <code>%s</code> in any folder address bar.</p>", address);
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(request, instructions),
            kTag, "HTML send");
    }
    return httpd_resp_sendstr_chunk(request, NULL);
}

static esp_err_t handle_get(httpd_req_t *request, const char *uri, const char *path,
    bool head_only)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        return send_status(request, "404 Not Found", "Resource not found");
    }
    if (S_ISDIR(info.st_mode)) {
        if (head_only) {
            return httpd_resp_sendstr(request, NULL);
        }
        return send_directory_html(request, uri, path);
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        return send_status(request, "403 Forbidden", "Cannot open file");
    }
    char length[32];
    snprintf(length, sizeof(length), "%llu", (unsigned long long)info.st_size);
    httpd_resp_set_type(request, "application/octet-stream");
    if (head_only) {
        httpd_resp_set_hdr(request, "Content-Length", length);
        fclose(file);
        return httpd_resp_sendstr(request, NULL);
    }

    char *buffer = malloc(WEBDAV_BUFFER_SIZE);
    if (!buffer) {
        fclose(file);
        return send_status(request, "500 Internal Server Error", "Out of memory");
    }
    esp_err_t err = ESP_OK;
    size_t count;
    while ((count = fread(buffer, 1, WEBDAV_BUFFER_SIZE, file)) > 0) {
        if (httpd_resp_send_chunk(request, buffer, count) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
    }
    free(buffer);
    fclose(file);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(request, NULL, 0);
    }
    return err;
}

static esp_err_t handle_put(httpd_req_t *request, const char *path)
{
    struct stat old_info;
    const bool existed = stat(path, &old_info) == 0;
    if (existed && S_ISDIR(old_info.st_mode)) {
        return send_status(request, "405 Method Not Allowed", "Cannot replace a directory");
    }
    char temporary[WEBDAV_PATH_SIZE + 16];
    int path_length = snprintf(temporary, sizeof(temporary), "%s.part", path);
    if (path_length < 0 || (size_t)path_length >= sizeof(temporary)) {
        return send_status(request, "414 URI Too Long", "Path is too long");
    }
    remove(temporary);
    FILE *file = fopen(temporary, "wb");
    if (!file) {
        return send_status(request, "507 Insufficient Storage", "Cannot create upload");
    }

    char *buffer = malloc(WEBDAV_BUFFER_SIZE);
    if (!buffer) {
        fclose(file);
        remove(temporary);
        return send_status(request, "500 Internal Server Error", "Out of memory");
    }
    size_t remaining = request->content_len;
    bool ok = true;
    while (remaining > 0) {
        size_t size = remaining > WEBDAV_BUFFER_SIZE ? WEBDAV_BUFFER_SIZE : remaining;
        int received = httpd_req_recv(request, buffer, size);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0 || fwrite(buffer, 1, received, file) != (size_t)received) {
            ok = false;
            break;
        }
        remaining -= received;
    }
    free(buffer);
    if (fflush(file) != 0 || fsync(fileno(file)) != 0) {
        ok = false;
    }
    if (fclose(file) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(temporary);
        return send_status(request, "500 Internal Server Error", "Upload failed");
    }
    if (existed && remove(path) != 0) {
        remove(temporary);
        return send_status(request, "500 Internal Server Error", "Cannot replace file");
    }
    if (rename(temporary, path) != 0) {
        remove(temporary);
        return send_status(request, "500 Internal Server Error", "Cannot finish upload");
    }
    storage_note_changed();
    return send_status(request, existed ? "204 No Content" : "201 Created", NULL);
}

static esp_err_t remove_resource(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    return (S_ISDIR(info.st_mode) ? rmdir(path) : remove(path)) == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t destination_path(httpd_req_t *request, char *uri, size_t size)
{
    char destination[WEBDAV_PATH_SIZE * 2];
    if (httpd_req_get_hdr_value_str(request, "Destination", destination,
        sizeof(destination)) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    return decode_path(destination, uri, size);
}

static esp_err_t check_overwrite(httpd_req_t *request, const char *path, bool *existed)
{
    *existed = access(path, F_OK) == 0;
    char overwrite = 'T';
    httpd_req_get_hdr_value_str(request, "Overwrite", &overwrite, 2);
    if (*existed && overwrite == 'F') {
        send_status(request, "412 Precondition Failed", "Destination exists");
        return ESP_ERR_INVALID_STATE;
    }
    if (*existed && remove_resource(path) != ESP_OK) {
        send_status(request, "403 Forbidden", "Cannot replace destination");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t handle_move(httpd_req_t *request, const char *path)
{
    char destination_uri[WEBDAV_PATH_SIZE];
    if (destination_path(request, destination_uri, sizeof(destination_uri)) != ESP_OK) {
        return send_status(request, "400 Bad Request", "Invalid Destination header");
    }
    char destination[WEBDAV_PATH_SIZE + 8];
    filesystem_path(destination_uri, destination, sizeof(destination));
    if (strcmp(path, STORAGE_BASE_PATH) == 0 || strcmp(destination, STORAGE_BASE_PATH) == 0) {
        return send_status(request, "403 Forbidden", "Cannot move the filesystem root");
    }
    if (strcmp(path, destination) == 0) {
        return send_status(request, "204 No Content", NULL);
    }
    bool existed;
    if (check_overwrite(request, destination, &existed) != ESP_OK) {
        return ESP_OK;
    }
    if (rename(path, destination) != 0) {
        return send_status(request, "500 Internal Server Error", "Move failed");
    }
    storage_note_changed();
    return send_status(request, existed ? "204 No Content" : "201 Created", NULL);
}

static esp_err_t handle_copy(httpd_req_t *request, const char *path)
{
    char destination_uri[WEBDAV_PATH_SIZE];
    if (destination_path(request, destination_uri, sizeof(destination_uri)) != ESP_OK) {
        return send_status(request, "400 Bad Request", "Invalid Destination header");
    }
    char destination[WEBDAV_PATH_SIZE + 8];
    filesystem_path(destination_uri, destination, sizeof(destination));
    if (strcmp(path, STORAGE_BASE_PATH) == 0 || strcmp(destination, STORAGE_BASE_PATH) == 0 ||
        strcmp(path, destination) == 0) {
        return send_status(request, "403 Forbidden", "Invalid copy source or destination");
    }
    struct stat info;
    if (stat(path, &info) != 0 || S_ISDIR(info.st_mode)) {
        return send_status(request, "501 Not Implemented", "Only file copies are supported");
    }
    bool existed;
    if (check_overwrite(request, destination, &existed) != ESP_OK) {
        return ESP_OK;
    }
    FILE *source = fopen(path, "rb");
    FILE *target = fopen(destination, "wb");
    char *buffer = malloc(WEBDAV_BUFFER_SIZE);
    if (!source || !target || !buffer) {
        if (source) fclose(source);
        if (target) fclose(target);
        free(buffer);
        return send_status(request, "500 Internal Server Error", "Copy failed");
    }
    bool ok = true;
    size_t count;
    while ((count = fread(buffer, 1, WEBDAV_BUFFER_SIZE, source)) > 0) {
        if (fwrite(buffer, 1, count, target) != count) {
            ok = false;
            break;
        }
    }
    free(buffer);
    fclose(source);
    if (fclose(target) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(destination);
        return send_status(request, "507 Insufficient Storage", "Copy failed");
    }
    storage_note_changed();
    return send_status(request, existed ? "204 No Content" : "201 Created", NULL);
}

static esp_err_t handle_lock(httpd_req_t *request, const char *uri)
{
    if (drain_body(request) != ESP_OK) {
        return send_status(request, "400 Bad Request", "Cannot read lock request");
    }
    httpd_resp_set_type(request, "application/xml; charset=utf-8");
    httpd_resp_set_hdr(request, "Lock-Token", "<" WEBDAV_LOCK_TOKEN ">");
    httpd_resp_set_hdr(request, "Timeout", "Second-3600");
    httpd_resp_sendstr_chunk(request,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\">"
        "<D:lockdiscovery><D:activelock><D:locktype><D:write/></D:locktype>"
        "<D:lockscope><D:exclusive/></D:lockscope><D:depth>infinity</D:depth>"
        "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>"
        WEBDAV_LOCK_TOKEN "</D:href></D:locktoken><D:lockroot><D:href>");
    httpd_resp_sendstr_chunk(request, uri);
    esp_err_t err = httpd_resp_sendstr_chunk(request,
        "</D:href></D:lockroot></D:activelock></D:lockdiscovery></D:prop>");
    if (err != ESP_OK) {
        return err;
    }
    return httpd_resp_sendstr_chunk(request, NULL);
}

static esp_err_t handle_webdav(httpd_req_t *request)
{
    if (strncmp(request->uri, "/-", 2) == 0 || strncmp(request->uri, "/__", 3) == 0) {
        return send_status(request, "404 Not Found", "Unrecognized device endpoint");
    }
    httpd_resp_set_hdr(request, "DAV", "1, 2");
    httpd_resp_set_hdr(request, "MS-Author-Via", "DAV");
    httpd_resp_set_hdr(request, "Allow",
        "OPTIONS, PROPFIND, PROPPATCH, GET, HEAD, PUT, DELETE, MKCOL, MOVE, COPY, LOCK, UNLOCK");
    if (request->method == HTTP_OPTIONS) {
        return httpd_resp_sendstr(request, NULL);
    }
    if (!s_storage_enabled || !storage_is_ready()) {
        return send_status(request, "503 Service Unavailable",
            storage_is_ready() ? "Switch to network mode before using WebDAV" : storage_error());
    }

    char uri[WEBDAV_PATH_SIZE];
    if (decode_path(request->uri, uri, sizeof(uri)) != ESP_OK) {
        return send_status(request, "400 Bad Request", "Invalid or unsafe path");
    }
    char path[WEBDAV_PATH_SIZE + 8];
    filesystem_path(uri, path, sizeof(path));

    switch (request->method) {
    case HTTP_PROPFIND:
        return handle_propfind_buffered(request, uri, path);
    case HTTP_PROPPATCH:
        return handle_propfind_buffered(request, uri, path);
    case HTTP_GET:
        return handle_get(request, uri, path, false);
    case HTTP_HEAD:
        return handle_get(request, uri, path, true);
    case HTTP_PUT:
        return handle_put(request, path);
    case HTTP_DELETE:
        if (strcmp(uri, "/") == 0) {
            return send_status(request, "403 Forbidden", "Cannot delete the root");
        }
        if (remove_resource(path) != ESP_OK) {
            return send_status(request, "403 Forbidden",
                "Delete failed; directory may not be empty");
        }
        storage_note_changed();
        return send_status(request, "204 No Content", NULL);
    case HTTP_MKCOL:
        if (access(path, F_OK) == 0) {
            return send_status(request, "405 Method Not Allowed", "Resource exists");
        }
        if (mkdir(path, 0775) != 0) {
            return send_status(request, "409 Conflict", "Cannot create directory");
        }
        storage_note_changed();
        return send_status(request, "201 Created", NULL);
    case HTTP_MOVE:
        return handle_move(request, path);
    case HTTP_COPY:
        return handle_copy(request, path);
    case HTTP_LOCK:
        return handle_lock(request, uri);
    case HTTP_UNLOCK:
        return send_status(request, "204 No Content", NULL);
    default:
        return send_status(request, "405 Method Not Allowed", "Unsupported WebDAV method");
    }
}

esp_err_t webdav_register(httpd_handle_t server, bool storage_enabled)
{
    s_storage_enabled = storage_enabled;
    const httpd_uri_t handler = {
        .uri = "/*",
        .method = HTTP_ANY,
        .handler = handle_webdav,
    };
    return httpd_register_uri_handler(server, &handler);
}
