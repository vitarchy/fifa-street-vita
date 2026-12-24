// language.h -- The language of the game, by its own numbers
#ifndef LANGUAGE_H
#define LANGUAGE_H

#define LANGUAGES 4	// English, French, German, Spanish

void language_start(void);
int language_have(int l);
int language_now(void);
int language_chosen(void);
void language_choose(int l);
int xbox_language(void);

#endif
