/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：独立 DRM-free MOBI / AZW3 (KF8) 书源，支持 PalmDOC / HUFF/CDIC 解压、章节切分、NCX 目录、插图与封面提取。
 * English: Independent DRM-free MOBI / AZW3 (KF8) book source supporting PalmDOC / HUFF/CDIC, chapters, NCX TOC, images and cover.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "html_text.h"

typedef struct book_mobi book_mobi_t;

esp_err_t book_mobi_open(const char *path, book_mobi_t **out);
void book_mobi_close(book_mobi_t *book);
size_t book_mobi_chapter_count(const book_mobi_t *book);
size_t book_mobi_navigation_count(book_mobi_t *book);
size_t book_mobi_navigation_chapter(book_mobi_t *book, size_t position);
esp_err_t book_mobi_navigation_title(book_mobi_t *book, size_t position, char *buf, size_t cap);
const char *book_mobi_navigation_anchor(book_mobi_t *book, size_t position);
size_t book_mobi_navigation_source_offset(book_mobi_t *book, size_t position);
esp_err_t book_mobi_chapter_title(book_mobi_t *book, size_t index, char *buf, size_t cap);
esp_err_t book_mobi_load(book_mobi_t *book, size_t index, html_text_t *out);
esp_err_t book_mobi_load_target(book_mobi_t *book, size_t index, const char *anchor,
                                 size_t source_offset, size_t *text_offset, html_text_t *out);
esp_err_t book_mobi_image(book_mobi_t *book, size_t chapter, const char *src, uint8_t **data, size_t *size, bool *png);
uint32_t book_mobi_total_bytes(const book_mobi_t *book);
uint32_t book_mobi_chapter_byte_offset(const book_mobi_t *book, size_t index);
esp_err_t book_mobi_cover_bounded(const char *path, uint8_t **data, size_t *size, bool *is_png, size_t budget);
esp_err_t book_mobi_metadata(const char *path, char *title, size_t title_cap, char *author, size_t author_cap);
esp_err_t book_mobi_image_dimensions(book_mobi_t *book, size_t chapter, const char *src, unsigned *width, unsigned *height);

#if KIIKO_BOARD_METALIO47
esp_err_t book_mobi_suspend_io(book_mobi_t *book);
esp_err_t book_mobi_resume_io(book_mobi_t *book);
#endif
