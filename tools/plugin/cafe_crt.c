#include <stddef.h>
#include <stdint.h>

/* An intrinsic here would recurse into this definition. */
#if defined(_MSC_VER)
#pragma function(memset)
#pragma function(memcpy)
#pragma function(memmove)
#pragma function(memcmp)
#endif

void *memset(void *dst, int c, size_t n)
{
	unsigned char *p;

	p = (unsigned char *)dst;
	while (n--)
		*p++ = (unsigned char)c;
	return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
	unsigned char *d;
	const unsigned char *s;

	d = (unsigned char *)dst;
	s = (const unsigned char *)src;
	while (n--)
		*d++ = *s++;
	return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
	unsigned char *d;
	const unsigned char *s;

	d = (unsigned char *)dst;
	s = (const unsigned char *)src;
	if (d == s || n == 0)
		return dst;
	if (d < s)
	{
		while (n--)
			*d++ = *s++;
		return dst;
	}
	d += n;
	s += n;
	while (n--)
		*--d = *--s;
	return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *x;
	const unsigned char *y;

	x = (const unsigned char *)a;
	y = (const unsigned char *)b;
	while (n--)
	{
		if (*x != *y)
			return (int)*x - (int)*y;
		x++;
		y++;
	}
	return 0;
}

#if defined(_MSC_VER)
int _fltused = 0;
#endif
