/* FPV Uhyliant: the frames the camera really gives, the part with no camera in it (see include/uh_fps_core.h). */
#include "uh_fps_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Index of `word` among the line's whitespace-separated words, -1 if not there. */
static int word_index(const char *line, size_t len, const char *word)
{
	size_t wlen = strlen(word), i = 0;
	int idx = 0;

	while (i < len) {
		while (i < len && (line[i] == ' ' || line[i] == '\t'))
			i++;
		if (i >= len)
			break;
		size_t start = i;
		while (i < len && line[i] != ' ' && line[i] != '\t')
			i++;
		if (i - start == wlen && !strncmp(line + start, word, wlen))
			return idx;
		idx++;
	}
	return -1;
}

/* The idx-th word of the line, as a number. */
static int word_value(const char *line, size_t len, int idx, double *out)
{
	size_t i = 0;
	int at = 0;

	while (i < len) {
		while (i < len && (line[i] == ' ' || line[i] == '\t'))
			i++;
		if (i >= len)
			break;
		size_t start = i;
		while (i < len && line[i] != ' ' && line[i] != '\t')
			i++;
		if (at++ == idx) {
			char num[32], *end;
			size_t n = i - start < sizeof(num) - 1 ? i - start : sizeof(num) - 1;
			memcpy(num, line + start, n);
			num[n] = 0;
			*out = strtod(num, &end);
			return end != num && *end == 0 ? 0 : -1;
		}
	}
	return -1;
}

int uh_fps_column(const char *text, const char *column, double *out)
{
	const char *line = text;

	if (!text || !column || !out)
		return -1;
	while (*line) {
		const char *eol = strchr(line, '\n');
		size_t len = eol ? (size_t)(eol - line) : strlen(line);
		int idx = word_index(line, len, column);
		if (idx >= 0) {
			const char *next = eol ? eol + 1 : line + len;
			const char *next_eol = strchr(next, '\n');
			size_t next_len = next_eol ? (size_t)(next_eol - next) : strlen(next);
			return word_value(next, next_len, idx, out);
		}
		if (!eol)
			break;
		line = eol + 1;
	}
	return -1;
}

uint32_t uh_fps_norm(uint32_t value)
{
	return value >= 1000 ? (value + 500) / 1000 : value;
}

uint32_t uh_fps_ir_lines(uint32_t height, uint32_t fps, uint32_t target_ms)
{
	uint32_t rows, frames, lines;

	if (!height || !fps || !target_ms)
		return 0;
	rows = (height + 31u) / 32u;
	frames = (fps * target_ms + 500u) / 1000u;
	if (frames < UH_FPS_IR_MIN_FRAMES)
		frames = UH_FPS_IR_MIN_FRAMES;
	lines = (rows + frames - 1u) / frames;
	if (lines < 1u)
		lines = 1u;
	return lines > rows ? rows : lines;
}

uint32_t uh_fps_ir_basis(uint32_t basis, double last, double now)
{
	double d = now - last;

	if (now < 1.0 || d > 1.0 || d < -1.0)
		return basis;
	return (uint32_t)(now + 0.5);
}

uint32_t uh_fps_target(uint32_t want, uint32_t rest_fps, double rest_until, double now)
{
	if (!want || !rest_fps || now >= rest_until)
		return want;
	if (rest_fps < UH_FPS_REST_MIN_FPS)
		rest_fps = UH_FPS_REST_MIN_FPS;
	return rest_fps < want ? rest_fps : want;
}

int uh_fps_rest_query(const char *query, int *on, uint32_t *fps)
{
	const char *p = query;
	int got_on = 0;

	if (!query || !on || !fps)
		return -1;
	*fps = UH_FPS_REST_FPS;
	while (*p) {
		const char *amp = strchr(p, '&');
		size_t len = amp ? (size_t)(amp - p) : strlen(p);
		char *end;
		unsigned long v;

		if (len > 3 && !strncmp(p, "on=", 3)) {
			v = strtoul(p + 3, &end, 10);
			if (end != p + len || v > 1)
				return -1;
			*on = (int)v;
			got_on = 1;
		} else if (len > 4 && !strncmp(p, "fps=", 4)) {
			v = strtoul(p + 4, &end, 10);
			if (end != p + len || v < 1 || v > 240)
				return -1;
			*fps = (uint32_t)v;
		} else if (len) {
			return -1;
		}
		if (!amp)
			break;
		p = amp + 1;
	}
	return got_on ? 0 : -1;
}

int uh_fps_status_line(char *buf, size_t len, uint32_t sensor, uint32_t want, uint32_t kicks, double venc,
	uint32_t ir_lines, uint32_t ir_fps, uint32_t rest)
{
	int venc10 = venc > 0 ? (int)(venc * 10 + 0.5) : 0;

	return snprintf(buf, len, "sensor %u %u kicks %u venc %d ir %u %u rest %u\n", sensor, want, kicks, venc10,
		ir_lines, ir_fps, rest);
}
