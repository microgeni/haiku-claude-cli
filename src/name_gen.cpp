// name_gen.cpp — see name_gen.h.

#include "name_gen.h"

#include <random>

namespace namegen {

namespace {

const char* const kFirst[] = {
	"Anna", "Erik", "Maja", "Oskar", "Elsa", "Lars", "Sara", "Johan",
	"Ida", "Nils", "Ebba", "Anton", "Stina", "Karl", "Freja", "Axel",
	"Linnea", "Gustav", "Wilma", "Hugo", "Astrid", "Viktor", "Signe",
	"Emil", "Tove", "Olof", "Alva", "Mattias", "Klara", "Sven", "Nora",
	"Magnus", "Selma", "Björn", "Lova", "Henrik", "Tuva", "Filip",
	"Agnes", "Isak", "Vera", "Rasmus", "Moa", "Petter", "Liv", "Elias",
};

const char* const kLast[] = {
	"Lindqvist", "Sandberg", "Holm", "Bergström", "Nyström", "Ekberg",
	"Åkesson", "Lundgren", "Forsberg", "Sjöberg", "Hellström", "Dahl",
	"Wikström", "Engström", "Björk", "Norberg", "Isaksson", "Blom",
	"Löfgren", "Söderberg", "Hedlund", "Öberg", "Strand", "Lind",
	"Falk", "Holmberg", "Nordin", "Ek", "Berglund", "Ström", "Sundin",
	"Vikander", "Hägg", "Almqvist", "Rosén", "Winter", "Kjellberg",
};

std::mt19937& Rng()
{
	static std::mt19937 rng{std::random_device{}()};
	return rng;
}

template <size_t N>
const char* Pick(const char* const (&table)[N])
{
	std::uniform_int_distribution<size_t> d(0, N - 1);
	return table[d(Rng())];
}

} // namespace

std::string Generate()
{
	return std::string(Pick(kFirst)) + " " + Pick(kLast);
}

std::string Initials(const std::string& name)
{
	// Append the whole UTF-8 sequence starting at `at`, not just one
	// byte: "Åkesson" must yield "Å", not a broken lead byte.
	auto appendChar = [&](std::string& out, size_t at) {
		out += name[at];
		for (size_t k = at + 1;
		     k < name.size() && (static_cast<unsigned char>(name[k]) & 0xC0) == 0x80;
		     ++k)
			out += name[k];
	};

	std::string out;
	const size_t first = name.find_first_not_of(' ');
	if (first == std::string::npos) return out;
	appendChar(out, first);
	const size_t space = name.find_last_of(' ');
	if (space != std::string::npos && space > first && space + 1 < name.size())
		appendChar(out, space + 1);
	return out;
}

} // namespace namegen
