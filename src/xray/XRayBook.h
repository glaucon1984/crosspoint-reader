#pragma once

#include <cstdint>
#include <string>

class Epub;

// X-Ray: cards about a book's characters and terms that show only what the reader has
// read so far. The data is a "kobalt-xray/1" sidecar beside the book; see docs/xray.md.
namespace xray {

// The last page the reader has seen, within one spine item.
struct ReadingSpot {
  int spineIndex = 0;
  int page = 0;       // from 0
  int pageCount = 0;  // best-known page count of the spine item
  // False while the spine item is still being laid out and pageCount is an estimate.
  bool pageCountExact = true;
};

// True when "<book without its last extension>.xray.json" exists beside the book.
bool bookHasSidecar(const std::string& bookPath);

// Keeps the sidecar beside a book that moved from one path to another. A sidecar that
// cannot follow is left where it is.
void moveSidecar(const std::string& fromBookPath, const std::string& toBookPath);

enum class LookupResult : uint8_t { Card, NoCard, Failed };

// Looks the selected text up in the book's sidecar and, on Card, fills the card's title
// and HTML. The first lookup in a book indexes the sidecar, and the first card counts the
// book's words; both are kept in the book cache and take a few seconds.
LookupResult lookUp(const Epub& epub, const ReadingSpot& spot, const std::string& selection, std::string& title,
                    std::string& html);

}  // namespace xray
