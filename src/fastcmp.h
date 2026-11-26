#ifndef __FASTCMP_H__
#define __FASTCMP_H__

#ifdef __cplusplus
extern "C" {
#endif

// returns false if s != c
// returns true if s == c
FUNCINLINE static ATTRINLINE dboolean fasticmp(const char *s, const char *c)
{
	if (toupper(*s) != toupper(*c)) return false;

	for (; *s && toupper(*s) == toupper(*c); s++, c++) ;
	return (*s == *c); // make sure both strings ended
}

// case-sensitive of the above
FUNCINLINE static ATTRINLINE PUREFUNC dboolean fastcmp(const char *s, const char *c)
{
	if ((*s) != (*c)) return false;

	for (; *s && *s == *c; s++, c++) ;
	return (*s == *c); // make sure both strings ended
}

// length-limited of the above
// only true if both strings are at least l characters long AND match, case-sensitively!
FUNCINLINE static ATTRINLINE PUREFUNC dboolean fastncmp(const char *s, const char *c, uint16_t l)
{
	if ((*s) != (*c)) return false;

	for (; *s && *s == *c && --l; s++, c++) ;
	return !l; // make sure you reached the end
}

#ifdef __cplusplus
} // extern "C"
#endif

#endif
