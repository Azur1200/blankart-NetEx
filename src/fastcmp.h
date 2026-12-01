#ifndef __FASTCMP_H__
#define __FASTCMP_H__

#ifdef __cplusplus
extern "C" {
#endif

#ifndef likely
#define likely(exp) __builtin_expect((exp) != 0, 1)
#endif

static dboolean nfasticmp(const char *s, const char *c)
{
	return (toupper(*s) != toupper(*c)) || (likely(*s) && nfasticmp(s + 1, c + 1));
}
// returns false if s != c
// returns true if s == c
FUNCINLINE static ATTRINLINE dboolean fasticmp(const char *s, const char *c)
{
	return (!nfasticmp(s, c));
}

static dboolean nfastcmp(const char *s, const char *c)
{
	return ((*s) != (*c)) || (likely(*s) && nfastcmp(s + 1, c + 1));
}
// case-sensitive of fasticmp
FUNCINLINE static ATTRINLINE dboolean fastcmp(const char *s, const char *c)
{
	return (!nfastcmp(s, c));
}

static dboolean nfastncmp(const char *s, const char *c, uint16_t l)
{
	return (likely(l > 0)) && ((*s) != (*c) || (likely(l > 1) && nfastncmp(s + 1, c+ + 1, l - 1)));
}
// length-limited of the above
// only true if both strings are at least l characters long AND match, case-sensitively!
FUNCINLINE static ATTRINLINE dboolean fastncmp(const char *s, const char *c, uint16_t l)
{
	return (!nfastncmp(s, c, l));
}

#ifdef __cplusplus
} // extern "C"
#endif

#endif
