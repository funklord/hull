/*
 * request.c -- the stdio requests and replies hull-nes and hull-snes
 * share (request.h).
 */
#include "request.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int play_parse(char *line, play_request *out)
{
	char *p = line;
	int   n = 0;

	memset(out, 0, sizeof *out);
	while (isspace((unsigned char)*p))
		p++;
	if (*p++ != '(')
		return -1;
	while (*p && *p != ')') {
		int list = 0;

		while (isspace((unsigned char)*p))
			p++;
		if (*p == ')' || !*p)
			break;
		char *start = p;
		if (*p == '"') {
			start = ++p;
			while (*p && *p != '"')
				p++;
			if (*p != '"')
				return -1;
		} else if (*p == '(') {
			int depth = 1;

			start = ++p;
			while (*p && depth > 0) {
				if (*p == '(')
					depth++;
				else if (*p == ')' && --depth == 0)
					break;
				p++;
			}
			if (*p != ')')
				return -1;
			list = 1;
		} else {
			while (*p && !isspace((unsigned char)*p) && *p != ')')
				p++;
		}
		char end = *p;
		*p = 0;
		if (n == 0) {
			if (list || strlen(start) >= sizeof out->word)
				return -1;
			strcpy(out->word, start);
		} else if (n <= PLAY_ARGS) {
			out->arg[n - 1] = start;
			out->list[n - 1] = (char)list;
		} else {
			return -1;
		}
		n++;
		/* A string's and a list's closing character is theirs; an atom's
		 * end may be the request's. */
		if (end == '"' || list)
			p++;
		else if (end == ')')
			break;
		else if (end)
			p++;
	}
	out->count = n - 1;
	return n > 0 ? 0 : -1;
}

int play_number(const char *text, unsigned long long *out)
{
	char *end;

	if (!text || !isdigit((unsigned char)*text))
		return -1;
	*out = strtoull(text, &end, 10);
	return *end ? -1 : 0;
}

int play_unhex(const char *text, uint8_t **out, size_t *length)
{
	size_t n = strlen(text);

	if (n % 2)
		return -1;
	uint8_t *bytes = malloc(n / 2 + 1);
	if (!bytes)
		return -1;
	for (size_t i = 0; i < n / 2; i++) {
		if (!isxdigit((unsigned char)text[2 * i]) || !isxdigit((unsigned char)text[2 * i + 1])) {
			free(bytes);
			return -1;
		}
		char pair[3] = {text[2 * i], text[2 * i + 1], 0};
		bytes[i] = (uint8_t)strtoul(pair, NULL, 16);
	}
	*out = bytes;
	*length = n / 2;
	return 0;
}

void play_put_text(const char *text)
{
	putchar('"');
	for (const char *p = text; *p; p++) {
		if (*p == '"' || *p == '\\')
			putchar('\\');
		putchar(isprint((unsigned char)*p) ? *p : '?');
	}
	putchar('"');
}

void play_put_hex(const uint8_t *bytes, size_t length)
{
	static const char digits[] = "0123456789abcdef";

	putchar('"');
	for (size_t i = 0; i < length; i++) {
		putchar(digits[bytes[i] >> 4]);
		putchar(digits[bytes[i] & 15]);
	}
	putchar('"');
}

void play_hex_reply(const char *name, const uint8_t *bytes, size_t length)
{
	printf("(%s ", name);
	play_put_hex(bytes, length);
	printf(")\n");
}

void play_error(const char *why)
{
	printf("(error ");
	play_put_text(why);
	printf(")\n");
}

uint8_t *play_read_file(const char *path, size_t *length, size_t most)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	size_t cap = 1u << 16, n = 0;
	uint8_t *data = malloc(cap);
	while (data) {
		size_t got = fread(data + n, 1, cap - n, f);
		n += got;
		if (n < cap)
			break;
		if (cap >= most) {
			free(data);
			data = NULL;
			break;
		}
		uint8_t *grown = realloc(data, cap * 2);
		if (!grown) {
			free(data);
			data = NULL;
			break;
		}
		data = grown;
		cap *= 2;
	}
	fclose(f);
	*length = n;
	return data;
}
