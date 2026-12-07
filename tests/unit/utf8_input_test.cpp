#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <string>
#include <vector>

#include "../../src/utf8_input.h"

namespace {

// Feed a whole byte string, collecting every code point produced.
std::vector<int> Decode(const std::string& bytes)
{
	utf8_input::Assembler assembler;
	std::vector<int> out;
	for (const char c : bytes) {
		int cp = 0;
		if (assembler.Feed(static_cast<unsigned char>(c), cp))
			out.push_back(cp);
	}
	return out;
}

} // namespace

TEST_CASE("ASCII passes straight through, control bytes included")
{
	CHECK(Decode("a\r\x1b\x7f") == std::vector<int>{'a', '\r', 0x1b, 0x7f});
	CHECK(Decode(std::string(1, '\0')) == std::vector<int>{0});
}

TEST_CASE("two, three and four byte sequences become one code point each")
{
	CHECK(Decode("\xC3\xA9") == std::vector<int>{0xE9});              // é
	CHECK(Decode("\xE2\x9C\x93") == std::vector<int>{0x2713});        // ✓
	CHECK(Decode("\xE6\x97\xA5") == std::vector<int>{0x65E5});        // 日
	CHECK(Decode("\xF0\x9F\x98\x80") == std::vector<int>{0x1F600});   // 😀
}

TEST_CASE("nothing is produced until the last byte of a sequence arrives")
{
	utf8_input::Assembler assembler;
	int cp = -1;
	CHECK_FALSE(assembler.Feed(0xE2, cp));
	CHECK_FALSE(assembler.Feed(0x9C, cp));
	CHECK(cp == -1);
	CHECK(assembler.Feed(0x93, cp));
	CHECK(cp == 0x2713);
}

TEST_CASE("mixed text keeps its order")
{
	CHECK(Decode("a\xC3\xA9" "b\xE6\x97\xA5" "c")
	      == std::vector<int>{'a', 0xE9, 'b', 0x65E5, 'c'});
}

TEST_CASE("a sequence cut short is dropped, the byte that cut it is kept")
{
	// Lead byte of a 3-byte sequence, then an ordinary key.
	CHECK(Decode("\xE2x") == std::vector<int>{'x'});
	// Cut short by Enter: the Enter must still be delivered.
	CHECK(Decode("\xE2\x9C\r") == std::vector<int>{'\r'});
	// Cut short by the start of another character, which then completes.
	CHECK(Decode("\xE2\xC3\xA9") == std::vector<int>{0xE9});
}

TEST_CASE("stray continuation bytes and invalid lead bytes are dropped")
{
	CHECK(Decode("a\x80\xBF" "b") == std::vector<int>{'a', 'b'});
	CHECK(Decode("a\xC0\xC1\xF5\xFF" "b") == std::vector<int>{'a', 'b'});
}

TEST_CASE("overlong encodings, surrogates and out-of-range values are dropped")
{
	CHECK(Decode("\xE0\x80\xAF").empty());       // overlong '/'
	CHECK(Decode("\xF0\x80\x80\xAF").empty());   // overlong '/'
	CHECK(Decode("\xED\xA0\x80").empty());       // U+D800
	CHECK(Decode("\xF4\x90\x80\x80").empty());   // U+110000
	// The assembler is usable again straight afterwards.
	CHECK(Decode("\xE0\x80\xAF" "ok") == std::vector<int>{'o', 'k'});
}

TEST_CASE("Reset forgets a partial sequence")
{
	utf8_input::Assembler assembler;
	int cp = 0;
	CHECK_FALSE(assembler.Feed(0xE2, cp));
	assembler.Reset();
	// Would have been taken as a continuation byte without the reset.
	CHECK_FALSE(assembler.Feed(0x9C, cp));
	CHECK(assembler.Feed('z', cp));
	CHECK(cp == 'z');
}
