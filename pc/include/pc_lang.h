#ifndef PC_LANG_H
#define PC_LANG_H

struct PcLangString {
    const char *file;
    const char *func;
    const char *sym;
    char *ptr;
    unsigned int cap;
};

void pc_lang_init(void);

#endif
