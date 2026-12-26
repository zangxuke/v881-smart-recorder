import re, sys
from pycparser import c_parser

PRE = """
typedef unsigned long size_t;
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef short int16_t;
typedef signed char int8_t;
typedef unsigned long long uint64_t;
typedef struct FILE FILE;
typedef struct cx_amr_enc cx_amr_enc_t;
int WIFEXITED(int);
int WEXITSTATUS(int);
char *getenv(const char *);
int snprintf(char *, unsigned long, const char *, ...);
int fprintf(FILE *, const char *, ...);
int printf(const char *, ...);
int atoi(const char *);
void *malloc(size_t);
void *realloc(void *, size_t);
void *calloc(size_t, size_t);
void free(void *);
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
char *strcpy(char *, const char *);
char *strncpy(char *, const char *, size_t);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
size_t strlen(const char *);
char *strstr(const char *, const char *);
char *strrchr(const char *, int);
char *strerror(int);
FILE *popen(const char *, const char *);
int pclose(FILE *);
char *fgets(char *, int, FILE *);
int system(const char *);
int access(const char *, int);
int unlink(const char *);
int close(int);
int mkstemp(char *);
FILE *fdopen(int, const char *);
FILE *fopen(const char *, const char *);
size_t fwrite(const void *, size_t, size_t, FILE *);
int fclose(FILE *);
int fseek(FILE *, long, int);
long ftell(FILE *);
void rewind(FILE *);
size_t fread(void *, size_t, size_t, FILE *);
int stat(const char *, void *);
double sin(double);
struct timespec { long tv_sec; long tv_nsec; };
int clock_gettime(int, struct timespec *);
typedef void *iconv_t;
iconv_t iconv_open(const char *, const char *);
size_t iconv(iconv_t, char **, size_t *, char **, size_t *);
int iconv_close(iconv_t);
struct stat { long st_size; };
struct tm { int tm_sec; int tm_min; int tm_hour; };
typedef long time_t;
struct tm *localtime(const time_t *);
size_t strftime(char *, size_t, const char *, const struct tm *);

unsigned long time(unsigned long *);
"""

def clean(s):
    s = re.sub(r'/\*.*?\*/', ' ', s, flags=re.S)
    s = re.sub(r'//[^\n]*', ' ', s)
    s = re.sub(r'#ifdef __cplusplus\s*\n\s*extern "C" \{\s*\n\s*#endif', '', s)
    s = re.sub(r'#ifdef __cplusplus\s*\n\s*\}\s*\n\s*#endif', '', s)
    s = re.sub(r'^\s*#.*$', '', s, flags=re.M)
    return s

def check(name, files):
    src = PRE + "".join(clean(open(f, encoding="utf-8").read()) for f in files)
    try:
        c_parser.CParser().parse(src, filename=name)
        print(name, "语法 OK")
    except Exception as e:
        print(name, "ERROR:", e)

check("cx_tts_engine.c", ["cx_tts_engine.h", "cx_tts_engine.c"])
check("cx_tts_file.c", ["cx_tts_file.h", "cx_tts_engine.h", "cx_tts_file.c"])
check("cx_tts_txt_test.c", ["cx_tts_file.h", "cx_tts_txt_test.c"])
