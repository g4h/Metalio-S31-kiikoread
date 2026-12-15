/* SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 * 中文：本地阅读器支持的文件格式；持久历史不是支持书源的依据。
 * English: Local reader file formats; persistent history never implies source support.
 */
#pragma once
#include <stdbool.h>
#include <string.h>
#include <strings.h>

/// 仅检查完整文件名的支持扩展名，不访问文件或修改记录。
/// Check the final filename for supported e-book formats without filesystem access or record mutation.
static inline bool book_ext_is_mobi(const char *ext) {
    return ext && (!strcasecmp(ext, ".mobi") || !strcasecmp(ext, ".azw3") || !strcasecmp(ext, ".azw"));
}

static inline bool book_ext_is_supported(const char *ext) {
    return ext && (!strcasecmp(ext, ".txt") || !strcasecmp(ext, ".epub") || book_ext_is_mobi(ext));
}

static inline bool book_file_path_is_mobi(const char *path) {
    if (!path || !*path) return false;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    return book_ext_is_mobi(strrchr(name, '.'));
}

static inline bool book_file_path_supported(const char *path) {
    if (!path || !*path) return false;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    return book_ext_is_supported(strrchr(name, '.'));
}
