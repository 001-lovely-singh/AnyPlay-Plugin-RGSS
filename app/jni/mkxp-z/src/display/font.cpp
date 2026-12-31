/*
** font.cpp
**
** This file is part of mkxp.
**
** Copyright (C) 2013 Jonas Kulla <Nyocurio@gmail.com>
**
** mkxp is free software: you can redistribute it and/or modify
** it under the terms of the GNU General Public License as published by
** the Free Software Foundation, either version 2 of the License, or
** (at your option) any later version.
**
** mkxp is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "font.h"

#include "sharedstate.h"
#include "filesystem.h"
#include "exception.h"
#include "boost-hash.h"
#include "util.h"
#include "config.h"

#include <string>
#include <map>
#include <vector>
#include <utility>

#ifdef MKXPZ_BUILD_XCODE
#include "filesystem/filesystem.h"
#endif

#include <SDL_ttf.h>

#ifndef MKXPZ_BUILD_XCODE
#ifndef MKXPZ_CJK_FONT
#include "liberation.ttf.xxd"
#else
#include "wqymicrohei.ttf.xxd"
#endif

#ifndef MKXPZ_CJK_FONT
#define BUNDLED_FONT liberation
#else
#define BUNDLED_FONT wqymicrohei
#endif

#define BUNDLED_FONT_DECL(FONT) \
	extern unsigned char assets_##FONT##_ttf[]; \
	extern unsigned int assets_##FONT##_ttf_len;

BUNDLED_FONT_DECL(liberation)

/* AnyPlay: second font, only for characters the chosen font does not have.
 * The built-in Liberation font has no Japanese / Chinese characters. */
#ifndef MKXPZ_CJK_FONT
#include "wqymicrohei.ttf.xxd"
#define ANYPLAY_FALLBACK_FONT 1
#endif

#define BUNDLED_FONT_D(f) assets_## f ##_ttf
#define BUNDLED_FONT_L(f) assets_## f ##_ttf_len

// Go fuck yourself CPP
#define BNDL_F_D(f) BUNDLED_FONT_D(f)
#define BNDL_F_L(f) BUNDLED_FONT_L(f)

#endif

static SDL_RWops *openBundledFont()
{
#ifndef MKXPZ_BUILD_XCODE
	return SDL_RWFromConstMem(BNDL_F_D(BUNDLED_FONT), BNDL_F_L(BUNDLED_FONT));
#else
	return SDL_RWFromFile(mkxp_fs::getPathForAsset("Fonts/liberation", "ttf").c_str(), "rb");
#endif
}

typedef std::pair<std::string, int> FontKey;

struct FontSet
{
	// 'Regular' style
	std::string regular;

	// Any other styles (used in case no 'Regular' exists)
	std::string other;
};

struct SharedFontStatePrivate
{
	/* Maps: font family name, To: substituted family name,
	 * as specified via configuration file / arguments */
	BoostHash<std::string, std::string> subs;

	/* Maps: font family name, To: set of physical
	 * font filenames located in "Fonts/" */
	BoostHash<std::string, FontSet> sets;

	/* Pool of already opened fonts; once opened, they are reused
	 * and never closed until the termination of the program */
	BoostHash<FontKey, TTF_Font*> pool;

	/* AnyPlay zip mode: unpacked font files; the open fonts read from these,
	 * so they live as long as the pool */
	std::map<std::string, std::vector<char> > zipFonts;
    
	/* AnyPlay: Maps: other names of a font (the names Windows uses),
	 * To: physical font filename located in "Fonts/" */
	BoostHash<std::string, std::string> aliases;

    /* Internal default font family that is used anytime an
     * empty/invalid family is requested */
    std::string defaultFamily;
};

SharedFontState::SharedFontState(const Config &conf)
{
	p = new SharedFontStatePrivate;

	/* Parse font substitutions */
	for (size_t i = 0; i < conf.fontSubs.size(); ++i)
	{
		const std::string &raw = conf.fontSubs[i];
		size_t sepPos = raw.find_first_of('>');

		if (sepPos == std::string::npos)
			continue;

		std::string from = raw.substr(0, sepPos);
		std::string to   = raw.substr(sepPos+1);

		p->subs.insert(from, to);
	}
}

SharedFontState::~SharedFontState()
{
	BoostHash<FontKey, TTF_Font*>::const_iterator iter;
	for (iter = p->pool.cbegin(); iter != p->pool.cend(); ++iter)
		TTF_CloseFont(iter->second);

	delete p;
}

/* AnyPlay: FreeType reports one family name per font, but Windows (and so the game's
 * scripts) often knows the same file by another one, e.g. "Rounded-X Mgen+ 1cp medium"
 * for the family "Rounded-X Mgen+ 1cp", or a Japanese name. These helpers read all
 * family / full names from the font's 'name' table. */
static unsigned int anyplayBE(const unsigned char *b, int bytes)
{
	unsigned int v = 0;

	for (int i = 0; i < bytes; ++i)
		v = (v << 8) | b[i];

	return v;
}

static bool anyplayReadAt(SDL_RWops *ops, unsigned int at, unsigned char *buf, unsigned int len)
{
	return SDL_RWseek(ops, at, RW_SEEK_SET) >= 0 && SDL_RWread(ops, buf, 1, len) == len;
}

static std::vector<std::string> anyplayFontNames(SDL_RWops *ops)
{
	std::vector<std::string> names;
	unsigned char head[16];
	unsigned int base = 0;

	if (!anyplayReadAt(ops, 0, head, 16))
		return names;

	/* Font collection: use the first font */
	if (anyplayBE(head, 4) == 0x74746366) /* 'ttcf' */
	{
		base = anyplayBE(head + 12, 4);

		if (!anyplayReadAt(ops, base, head, 12))
			return names;
	}

	unsigned int tables = anyplayBE(head + 4, 2);
	unsigned int table = 0, length = 0;

	for (unsigned int i = 0; i < tables && i < 128; ++i)
	{
		unsigned char entry[16];

		if (!anyplayReadAt(ops, base + 12 + i * 16, entry, 16))
			return names;

		if (anyplayBE(entry, 4) == 0x6E616D65) /* 'name' */
		{
			table = anyplayBE(entry + 8, 4);
			length = anyplayBE(entry + 12, 4);
			break;
		}
	}

	if (length < 6 || length > 1024 * 1024)
		return names;

	std::vector<unsigned char> data(length);

	if (!anyplayReadAt(ops, table, &data[0], length))
		return names;

	unsigned int count = anyplayBE(&data[2], 2);
	unsigned int strings = anyplayBE(&data[4], 2);

	for (unsigned int i = 0; i < count && 6 + (i + 1) * 12 <= length; ++i)
	{
		const unsigned char *r = &data[6 + i * 12];
		unsigned int platform = anyplayBE(r, 2);
		unsigned int id = anyplayBE(r + 6, 2);
		unsigned int len = anyplayBE(r + 8, 2);
		unsigned int at = strings + anyplayBE(r + 10, 2);

		/* 1 = family, 4 = full name; only Unicode (Windows) records */
		if ((id != 1 && id != 4) || platform != 3 || at + len > length)
			continue;

		std::string name;

		for (unsigned int k = 0; k + 1 < len; k += 2)
		{
			unsigned int c = anyplayBE(&data[at + k], 2);

			if (c < 0x80)
			{
				name += static_cast<char>(c);
			}
			else if (c < 0x800)
			{
				name += static_cast<char>(0xC0 | (c >> 6));
				name += static_cast<char>(0x80 | (c & 0x3F));
			}
			else
			{
				name += static_cast<char>(0xE0 | (c >> 12));
				name += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
				name += static_cast<char>(0x80 | (c & 0x3F));
			}
		}

		if (!name.empty())
			names.push_back(name);
	}

	return names;
}

/* Point size that makes the font's whole line [size] pixels high, which is how
 * Windows sizes RPG Maker text. Used only for fonts found by one of their other
 * names; 0 if it cannot be measured. */
static int anyplayWindowsSize(SDL_RWops *ops, int size)
{
	TTF_Font *probe = TTF_OpenFontRW(ops, 0, 100);
	int height = probe ? TTF_FontHeight(probe) : 0;

	if (probe)
		TTF_CloseFont(probe);

	SDL_RWseek(ops, 0, RW_SEEK_SET);

	return height > 0 ? (size * 100 + height / 2) / height : 0;
}

void SharedFontState::initFontSetCB(SDL_RWops &ops,
                                    const std::string &filename)
{
	TTF_Font *font = TTF_OpenFontRW(&ops, 0, 0);

	if (!font)
		return;

	std::string family = TTF_FontFaceFamilyName(font);
	std::string style = TTF_FontFaceStyleName(font);

	TTF_CloseFont(font);

	const std::vector<std::string> names = anyplayFontNames(&ops);

	for (size_t i = 0; i < names.size(); ++i)
		if (names[i] != family && (style == "Regular" || !p->aliases.contains(names[i])))
			p->aliases[names[i]] = filename;

	FontSet &set = p->sets[family];

	if (style == "Regular")
		set.regular = filename;
	else
		set.other = filename;
}

/* The whole file as bytes; throws like openReadRaw when it cannot be read */
static void anyplayReadWhole(const char *path, std::vector<char> &data)
{
	SDL_RWops *src = SDL_AllocRW();
	shState->fileSystem().openReadRaw(*src, path, true);

	Sint64 size = SDL_RWsize(src);
	size_t done = 0;

	if (size > 0)
	{
		data.resize(size);

		while (done < data.size())
		{
			size_t got = SDL_RWread(src, &data[done], 1, data.size() - done);

			if (got == 0)
				break;

			done += got;
		}
	}

	SDL_RWclose(src);

	if (done == 0 || done != data.size())
	{
		data.clear();
		throw Exception(Exception::SDLError, "Could not read font %s", path);
	}
}

_TTF_Font *SharedFontState::getFont(std::string family,
                                    int size)
{
    
    if (family.empty())
        family = p->defaultFamily;
    
	/* Check for substitutions */
	if (p->subs.contains(family))
		family = p->subs[family];

	/* Find out if the font asset exists */
	const FontSet &req = p->sets[family];

	std::string alias;

	if (req.regular.empty() && req.other.empty())
	{
		if (p->aliases.contains(family))
			/* Known by another of its names */
			alias = p->aliases[family];
		else
			/* Doesn't exist; use built-in font */
			family = "";
	}

	FontKey key(family, size);

	TTF_Font *font = p->pool.value(key);

	if (font)
		return font;

	/* Not in pool; open new handle */
	SDL_RWops *ops;

	if (family.empty())
	{
		/* Built-in font */
		ops = openBundledFont();
	}
	else
	{
		/* Use 'other' path as alternative in case
		 * we have no 'regular' styled font asset */
		const char *path = !alias.empty() ? alias.c_str()
		                 : !req.regular.empty()
		                 ? req.regular.c_str() : req.other.c_str();

		if (shState->fileSystem().zipMode())
		{
			/* AnyPlay: FreeType jumps around in the font file for every new
			 * character. Inside a zip each jump backwards means unpacking the
			 * file again from its start, so text takes seconds. Unpack it once
			 * and keep it in memory (shared by all sizes of this font). */
			std::vector<char> &data = p->zipFonts[path];

			if (data.empty())
				anyplayReadWhole(path, data);

			ops = SDL_RWFromConstMem(&data[0], data.size());
		}
		else
		{
			ops = SDL_AllocRW();
			shState->fileSystem().openReadRaw(*ops, path, true);
		}
	}

	// FIXME 0.9 is guesswork at this point
//	float gamma = (96.0/45.0)*(5.0/14.0)*(size-5);
//	font = TTF_OpenFontRW(ops, 1, gamma /** .90*/);
	int points = alias.empty() ? 0 : anyplayWindowsSize(ops, size);

	if (points <= 0)
		points = size * 0.90f;

	font = TTF_OpenFontRW(ops, 1, points);

	if (!font)
		throw Exception(Exception::SDLError, "%s", SDL_GetError());

	p->pool.insert(key, font);

	return font;
}

/* Next code point of a UTF-8 string; advances [s] */
static unsigned int anyplayNextChar(const unsigned char *&s)
{
	unsigned int c = *s++;
	int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;

	if (more)
		c &= 0x3F >> more;

	while (more-- > 0 && (*s & 0xC0) == 0x80)
		c = (c << 6) | (*s++ & 0x3F);

	return c;
}

/* True only if [fallback] draws this text better: it has at least one character
 * that [font] lacks, and lacks none that [font] has. Text that [font] can draw
 * completely is never touched. */
static bool anyplayNeedsFallback(TTF_Font *font, TTF_Font *fallback, const char *str)
{
	const unsigned char *s = reinterpret_cast<const unsigned char*>(str);
	bool gain = false;

	while (*s)
	{
		unsigned int c = anyplayNextChar(s);

		if (c < 0xA0 || c > 0xFFFF)
			continue;

		bool inFont = TTF_GlyphIsProvided(font, static_cast<Uint16>(c)) != 0;
		bool inFallback = TTF_GlyphIsProvided(fallback, static_cast<Uint16>(c)) != 0;

		if (!inFont && inFallback)
			gain = true;
		else if (inFont && !inFallback)
			return false;
	}

	return gain;
}

_TTF_Font *SharedFontState::fontForText(_TTF_Font *font, int size, const char *str)
{
#ifdef ANYPLAY_FALLBACK_FONT
	/* Plain ASCII (the common case): nothing to check */
	const unsigned char *s = reinterpret_cast<const unsigned char*>(str);
	while (*s && *s < 0x80)
		++s;

	if (!*s)
		return font;

	FontKey key("\x01" "anyplay-cjk", size);
	TTF_Font *fallback = p->pool.value(key);

	if (!fallback)
	{
		SDL_RWops *ops = SDL_RWFromConstMem(assets_wqymicrohei_ttf, assets_wqymicrohei_ttf_len);
		fallback = TTF_OpenFontRW(ops, 1, size * 0.90f);

		if (!fallback)
			return font;

		p->pool.insert(key, fallback);
	}

	if (anyplayNeedsFallback(font, fallback, str))
		return fallback;
#else
	(void) size;
	(void) str;
#endif
	return font;
}

bool SharedFontState::fontPresent(std::string family) const
{
	/* Check for substitutions */
	if (p->subs.contains(family))
		family = p->subs[family];

	const FontSet &set = p->sets[family];

	return !(set.regular.empty() && set.other.empty()) || p->aliases.contains(family);
}

_TTF_Font *SharedFontState::openBundled(int size)
{
	SDL_RWops *ops = openBundledFont();

	return TTF_OpenFontRW(ops, 1, size);
}

void SharedFontState::setDefaultFontFamily(const std::string &family) {
    p->defaultFamily = family;
}

void pickExistingFontName(const std::vector<std::string> &names,
                          std::string &out,
                          const SharedFontState &sfs)
{
	/* Note: In RMXP, a names array with no existing entry
	 * results in no text being drawn at all (same for "" and []);
	 * we can't replicate this in mkxp due to the default substitute. */

	for (size_t i = 0; i < names.size(); ++i)
	{
		if (sfs.fontPresent(names[i]))
		{
			out = names[i];
			return;
		}
	}

	out = "";
}


struct FontPrivate
{
	std::string name;
	int size;
	bool bold;
	bool italic;
	bool outline;
	bool shadow;
	Color *color;
	Color *outColor;

	Color colorTmp;
	Color outColorTmp;

	static std::string defaultName;
	static int defaultSize;
	static bool defaultBold;
	static bool defaultItalic;
	static bool defaultOutline;
	static bool defaultShadow;
	static Color *defaultColor;
	static Color *defaultOutColor;

	static Color defaultColorTmp;
	static Color defaultOutColorTmp;

	static std::vector<std::string> initialDefaultNames;

	/* The actual font is opened as late as possible
	 * (when it is queried by a Bitmap), prior it is
	 * set to null */
	TTF_Font *sdlFont;

	FontPrivate(int size)
	    : size(size),
	      bold(defaultBold),
	      italic(defaultItalic),
	      outline(defaultOutline),
	      shadow(defaultShadow),
	      color(&colorTmp),
	      outColor(&outColorTmp),
	      colorTmp(*defaultColor),
	      outColorTmp(*defaultOutColor),
	      sdlFont(0)
	{}

	FontPrivate(const FontPrivate &other)
	    : name(other.name),
	      size(other.size),
	      bold(other.bold),
	      italic(other.italic),
	      outline(other.outline),
	      shadow(other.shadow),
	      color(&colorTmp),
	      outColor(&outColorTmp),
	      colorTmp(*other.color),
	      outColorTmp(*other.outColor),
	      sdlFont(other.sdlFont)
	{}

	void operator=(const FontPrivate &o)
	{
		 name     =  o.name;
		 size     =  o.size;
		 bold     =  o.bold;
		 italic   =  o.italic;
		 outline  =  o.outline;
		 shadow   =  o.shadow;
		*color    = *o.color;
		*outColor = *o.outColor;

		sdlFont = 0;
	}
};

std::string FontPrivate::defaultName     = "Arial";
int         FontPrivate::defaultSize     = 22;
bool        FontPrivate::defaultBold     = false;
bool        FontPrivate::defaultItalic   = false;
bool        FontPrivate::defaultOutline  = false; /* Inited at runtime */
bool        FontPrivate::defaultShadow   = false; /* Inited at runtime */
Color      *FontPrivate::defaultColor    = &FontPrivate::defaultColorTmp;
Color      *FontPrivate::defaultOutColor = &FontPrivate::defaultOutColorTmp;

Color FontPrivate::defaultColorTmp(255, 255, 255, 255);
Color FontPrivate::defaultOutColorTmp(0, 0, 0, 128);

std::vector<std::string> FontPrivate::initialDefaultNames;

bool Font::doesExist(const char *name)
{
	if (!name)
		return false;

	return shState->fontState().fontPresent(name);
}

Font::Font(const std::vector<std::string> *names,
           int size)
{
	p = new FontPrivate(size ? size : FontPrivate::defaultSize);

	if (names)
		setName(*names);
	else
		p->name = FontPrivate::defaultName;
}

Font::Font(const Font &other)
{
	p = new FontPrivate(*other.p);
}

Font::~Font()
{
	delete p;
}

const Font &Font::operator=(const Font &o)
{
	*p = *o.p;

	return o;
}

void Font::setName(const std::vector<std::string> &names)
{
	pickExistingFontName(names, p->name, shState->fontState());
	p->sdlFont = 0;
}

void Font::setSize(int value)
{
	if (p->size == value)
		return;

	/* Catch illegal values (according to RMXP) */
	if (value < 6 || value > 96)
		throw Exception(Exception::ArgumentError, "%s", "bad value for size");

	p->size = value;
	p->sdlFont = 0;
}

static void guardDisposed() {}

DEF_ATTR_RD_SIMPLE(Font, Size, int, p->size)

DEF_ATTR_SIMPLE(Font, Bold,     bool,    p->bold)
DEF_ATTR_SIMPLE(Font, Italic,   bool,    p->italic)
DEF_ATTR_SIMPLE(Font, Shadow,   bool,    p->shadow)
DEF_ATTR_SIMPLE(Font, Outline,  bool,    p->outline)
DEF_ATTR_SIMPLE(Font, Color,    Color&, *p->color)
DEF_ATTR_SIMPLE(Font, OutColor, Color&, *p->outColor)

DEF_ATTR_SIMPLE_STATIC(Font, DefaultSize,     int,     FontPrivate::defaultSize)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultBold,     bool,    FontPrivate::defaultBold)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultItalic,   bool,    FontPrivate::defaultItalic)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultShadow,   bool,    FontPrivate::defaultShadow)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultOutline,  bool,    FontPrivate::defaultOutline)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultColor,    Color&, *FontPrivate::defaultColor)
DEF_ATTR_SIMPLE_STATIC(Font, DefaultOutColor, Color&, *FontPrivate::defaultOutColor)

void Font::setDefaultName(const std::vector<std::string> &names,
                          const SharedFontState &sfs)
{
	pickExistingFontName(names, FontPrivate::defaultName, sfs);
}

const std::vector<std::string> &Font::getInitialDefaultNames()
{
	return FontPrivate::initialDefaultNames;
}

void Font::initDynAttribs()
{
	p->color = new Color(p->colorTmp);

	if (rgssVer >= 3)
		p->outColor = new Color(p->outColorTmp);;
}

void Font::initDefaultDynAttribs()
{
	FontPrivate::defaultColor = new Color(FontPrivate::defaultColorTmp);

	if (rgssVer >= 3)
		FontPrivate::defaultOutColor = new Color(FontPrivate::defaultOutColorTmp);
}

void Font::initDefaults(const SharedFontState &sfs)
{
	std::vector<std::string> &names = FontPrivate::initialDefaultNames;

	switch (rgssVer)
	{
	case 1 :
		// FIXME: Japanese version has "MS PGothic" instead
		names.push_back("Arial");
		break;

	case 2 :
		names.push_back("UmePlus Gothic");
		names.push_back("MS Gothic");
		names.push_back("Courier New");
		break;

	default:
	case 3 :
		names.push_back("VL Gothic");
	}

	setDefaultName(names, sfs);

	FontPrivate::defaultOutline = (rgssVer >= 3 ? true : false);
	FontPrivate::defaultShadow  = (rgssVer == 2 ? true : false);
}

_TTF_Font *Font::getSdlFont()
{
	if (!p->sdlFont)
		p->sdlFont = shState->fontState().getFont(p->name.c_str(),
		                                          p->size);

	int style = TTF_STYLE_NORMAL;

	if (p->bold)
		style |= TTF_STYLE_BOLD;

	if (p->italic)
		style |= TTF_STYLE_ITALIC;

	TTF_SetFontStyle(p->sdlFont, style);

	return p->sdlFont;
}

_TTF_Font *Font::getSdlFontFor(const char *str)
{
	TTF_Font *font = getSdlFont();
	TTF_Font *use = shState->fontState().fontForText(font, p->size, str);

	if (use != font)
		TTF_SetFontStyle(use, TTF_GetFontStyle(font));

	return use;
}
