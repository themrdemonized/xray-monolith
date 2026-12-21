#include "stdafx.h"
#include "xrParams.h"

#include <magic_enum/magic_enum.hpp>

namespace
{
	bool IsSeparator(char c)
	{
		return c == ' ' || c == '\t';
	}

	// Next whitespace-delimited token of a command line; a double-quoted span is part of the token it sits in.
	bool NextToken(const char*& cursor, const char*& begin, const char*& end)
	{
		while (IsSeparator(*cursor))
			++cursor;
		if (!*cursor)
			return false;

		begin = cursor;
		while (*cursor && !IsSeparator(*cursor))
		{
			if (*cursor == '"')
			{
				const char* close = strchr(cursor + 1, '"');
				cursor = close ? close + 1 : cursor + strlen(cursor);
			}
			else
				++cursor;
		}
		end = cursor;
		return true;
	}

	char NormalizeChar(char c)
	{
		return c == '-' ? '_' : char(tolower(static_cast<unsigned char>(c)));
	}

	// Token text after its leading dashes, or nullptr when the token is not a flag.
	const char* FlagName(const char* begin, const char* end)
	{
		if (begin == end || *begin != '-')
			return nullptr;
		while (begin < end && *begin == '-')
			++begin;
		return begin;
	}

	bool NameEquals(const char* text, size_t length, LPCSTR name)
	{
		if (strlen(name) != length)
			return false;
		for (size_t i = 0; i < length; ++i)
			if (NormalizeChar(text[i]) != NormalizeChar(name[i]))
				return false;
		return true;
	}

	// A value token without its surrounding quotes; an unterminated quote runs to the end of the token.
	bool CopyValue(const char* begin, const char* end, char* out, size_t cap)
	{
		if (begin < end && *begin == '"')
		{
			++begin;
			if (begin < end && end[-1] == '"')
				--end;
		}
		const size_t length = size_t(end - begin);
		if (!length)
			return false;
		const size_t copied = _min(length, cap - 1);
		memcpy(out, begin, copied);
		out[copied] = 0;
		return true;
	}
}

void xrParams::LoadParams()
{
	const char* cursor = Core.Params;
	if (!cursor)
		return;
	const char *begin, *end;
	while (NextToken(cursor, begin, end))
	{
		const char* name = FlagName(begin, end);
		if (!name)
			continue;

		xr_string Command(name, size_t(end - name));
		for (char& c : Command)
			c = NormalizeChar(c);

		// Special handle for some commands
		if (Command == "60hz") Command = "_" + Command;

		auto EnumData = magic_enum::enum_cast<ECoreParams>(Command);
		if (EnumData.has_value())
		{
			Core.ParamsData.set(EnumData.value(), true);
		}
	}
}

bool xrParams::HasFlag(LPCSTR name)
{
	const char* cursor = Core.Params ? Core.Params : "";
	const char *begin, *end;
	while (NextToken(cursor, begin, end))
	{
		const char* word = FlagName(begin, end);
		if (word && NameEquals(word, size_t(end - word), name))
			return true;
	}
	return false;
}

bool xrParams::GetFlagValue(LPCSTR name, char* out, size_t cap)
{
	if (!out || !cap)
		return false;

	const char* cursor = Core.Params ? Core.Params : "";
	const char *begin, *end;
	while (NextToken(cursor, begin, end))
	{
		const char* word = FlagName(begin, end);
		if (!word)
			continue;

		const char* equals = static_cast<const char*>(memchr(word, '=', size_t(end - word)));
		if (equals)
		{
			if (NameEquals(word, size_t(equals - word), name) && CopyValue(equals + 1, end, out, cap))
				return true;
			continue;
		}
		if (!NameEquals(word, size_t(end - word), name))
			continue;

		// Bare flag: its value is the next token unless that is another flag.
		const char *value_begin, *value_end;
		if (!NextToken(cursor, value_begin, value_end))
			return false;
		if (*value_begin == '-')
		{
			cursor = value_begin;
			continue;
		}
		if (CopyValue(value_begin, value_end, out, cap))
			return true;
	}
	return false;
}
