#ifndef RVOS_CTYPE_H
#define RVOS_CTYPE_H

#ifdef __cplusplus
extern "C" {
#endif

int toupper(int c);
int tolower(int c);
int isdigit(int c);
int isspace(int c);
int isalpha(int c);
int isalnum(int c);
int isxdigit(int c);

#ifdef __cplusplus
}
#endif

#endif
