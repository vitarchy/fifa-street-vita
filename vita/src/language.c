// language.c -- The language of the game: English, French and German are on the disc; Spanish is ours
//
// The game knows eight languages by number and asks the disc for FE<name>.LOC and MC<name>.LOC. This edition
// has three, and the screen to choose one, which it only opens from its options. The port asks once, after the
// legal notice, and keeps the answer in language.txt. The Spanish files are made on the console, from the
// user's own English ones and the texts in spanish.h
#include <psp2/apputil.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/system_param.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "language.h"
#include "spanish.h"

#define DATA "ux0:data/fifastreet/data/"
#define CHOICE "ux0:data/fifastreet/language.txt"

static const char *const names[LANGUAGES] = { "english", "french", "german", "spanish" };
static int language = -1, chosen;

static void *read_file(const char *path, uint32_t *size) {
	void *data = NULL;
	SceUID f = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (f < 0)
		return NULL;
	SceOff n = sceIoLseek(f, 0, SCE_SEEK_END);
	sceIoLseek(f, 0, SCE_SEEK_SET);
	if (n > 0 && n < 0x100000 && (data = malloc(n)) && sceIoRead(f, data, n) != n) {
		free(data);
		data = NULL;
	}
	sceIoClose(f);
	*size = n;
	return data;
}

static uint32_t get32(const uint8_t *p) {
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

// A .LOC: a header with the offset of its texts at 16; there "LOCL", size, 0, count, an offset for each text and the
// texts, two bytes a letter with a zero at the end; then the table that finds a text by its name
static void make_file(const char *from, const char *to, const char *text, uint32_t count) {
	uint32_t size, old_size = 0, i;
	uint8_t *old = NULL, *made = NULL, *english = read_file(from, &size);
	if (!english || size < 0x24 || memcmp(english, "LOCH", 4))
		goto out;
	const uint32_t texts = get32(english + 16);
	if (texts > size - 16 || memcmp(english + texts, "LOCL", 4) || get32(english + texts + 12) != count
		|| get32(english + texts + 4) > size - texts) {
		fprintf(stderr, "[LANG] %s is not the one the Spanish texts were made for\n", from);
		goto out;
	}
	const uint32_t after = texts + get32(english + texts + 4);
	uint32_t length = 0;
	const char *s = text;
	for (i = 0; i < count; i++) {
		length += strlen(s) + 1;
		s += strlen(s) + 1;
	}
	made = calloc(1, texts + 16 + count * 4 + length * 2 + 4 + size - after);
	if (!made)
		goto out;
	memcpy(made, english, texts + 16);
	uint32_t at = 16 + count * 4;
	for (i = 0, s = text; i < count; i++) {
		memcpy(made + texts + 16 + i * 4, &at, 4);
		do {	// (UTF-8, at most three bytes a letter)
			const uint8_t *u = (const uint8_t *)s;
			uint16_t c = *u;
			int n = 1;
			if (c >= 0xE0) {
				c = (c & 0xF) << 12 | (u[1] & 0x3F) << 6 | (u[2] & 0x3F);
				n = 3;
			} else if (c >= 0xC0) {
				c = (c & 0x1F) << 6 | (u[1] & 0x3F);
				n = 2;
			}
			memcpy(made + texts + at, &c, 2);
			at += 2;
			s += n;
			if (!c)
				break;
		} while (1);
	}
	at = (at + 3) & ~3;
	memcpy(made + texts + 4, &at, 4);
	memcpy(made + texts + at, english + after, size - after);
	const uint32_t total = texts + at + size - after;
	old = read_file(to, &old_size);
	if (!old || old_size != total || memcmp(old, made, total)) {
		SceUID f = sceIoOpen(to, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
		const int done = f >= 0 && sceIoWrite(f, made, total) == (int)total;
		if (f >= 0)
			sceIoClose(f);
		if (!done)
			sceIoRemove(to);
		fprintf(stderr, "[LANG] %s %s\n", to, done ? "made" : "could not be written");
	}
out:
	free(old);
	free(made);
	free(english);
}

static int exists(const char *path) {
	SceIoStat st;
	return sceIoGetstat(path, &st) >= 0;
}

// Has the user got the files of a language?
int language_have(int l) {
	static const char *const files[LANGUAGES] = { DATA "FEENG.loc", DATA "FEFR.loc", DATA "FEGER.loc", DATA "FESP.loc" };
	return exists(files[l]);
}

// Before the game starts. FIFS_LANG=<name> is for that time only, and nothing is asked
void language_start(void) {
	const char *name = getenv("FIFS_LANG");
	char line[16] = "";
	int i, system = -1;
	make_file(DATA "FEENG.loc", DATA "FESP.loc", spanish_fe, SPANISH_FE_COUNT);
	make_file(DATA "MCENG.loc", DATA "MCSP.loc", spanish_mc, SPANISH_MC_COUNT);
	if (!name) {
		FILE *f = fopen(CHOICE, "r");
		if (f) {
			if (fscanf(f, "%15s", line) == 1)
				name = line;
			fclose(f);
		}
	}
	for (i = 0; name && i < LANGUAGES; i++)
		if (!strcmp(name, names[i]) && language_have(i)) {
			language = i;
			chosen = 1;
		}
	if (!chosen) {	// The console's own, until the player says
		SceAppUtilInitParam init;
		SceAppUtilBootParam boot;
		memset(&init, 0, sizeof(init));
		memset(&boot, 0, sizeof(boot));
		sceAppUtilInit(&init, &boot);
		sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &system);
		language = system == SCE_SYSTEM_PARAM_LANG_FRENCH ? 1 : system == SCE_SYSTEM_PARAM_LANG_GERMAN ? 2
			: system == SCE_SYSTEM_PARAM_LANG_SPANISH ? 3 : 0;
		if (!language_have(language))
			language = 0;
	}
	fprintf(stderr, "[LANG] %s (%s; the console's is %d)\n", names[language], chosen ? "chosen" : "to be asked", system);
}

int language_now(void) {
	return language;
}

int language_chosen(void) {
	return chosen;
}

// The player has left the screen with this one
void language_choose(int l) {
	if (l < 0 || l >= LANGUAGES || (chosen && l == language))
		return;
	language = l;
	chosen = 1;
	FILE *f = fopen(CHOICE, "w");
	if (f) {
		fprintf(f, "%s\n", names[l]);
		fclose(f);
	}
	fprintf(stderr, "[LANG] the player chose %s\n", names[l]);
}

// What the Xbox says of itself (1 English, 3 German, 4 French): the game takes from it the language of its texts and of its
// commentary. It does not know what to do with a Spanish console: native.c tells it
int xbox_language(void) {
	return language == 1 ? 4 : language == 2 ? 3 : 1;
}
