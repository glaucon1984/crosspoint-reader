#include "XRayBook.h"

#include <Arduino.h>
#include <Epub.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <Print.h>
#include <XRayIndex.h>
#include <XRayText.h>
#include <XRayWordCounter.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xray {

namespace {

constexpr char SIDECAR_SUFFIX[] = ".xray.json";
// Both live in the book cache and are rebuilt when missing or out of date.
constexpr char INDEX_FILE[] = "/xray.idx";
constexpr char WORDS_FILE[] = "/xray-words.bin";
// Change the last character when WordCounter counts differently: stored counts are then recounted.
constexpr char WORDS_MAGIC[4] = {'X', 'R', 'W', '1'};
constexpr size_t WORDS_HEADER_BYTES = 12;
// Indexing and counting read hundreds of kilobytes on the loop task: let others run.
constexpr size_t YIELD_EVERY_BYTES = 32 * 1024;

std::string sidecarPath(const std::string& bookPath) {
  const size_t slash = bookPath.find_last_of('/');
  const size_t dot = bookPath.find_last_of('.');
  const bool hasExtension = dot != std::string::npos && dot > 0 && (slash == std::string::npos || dot > slash + 1);
  return bookPath.substr(0, hasExtension ? dot : std::string::npos) + SIDECAR_SUFFIX;
}

class FileSource final : public Source {
 public:
  explicit FileSource(HalFile& file) : file(file) {}

  int read(uint8_t* buffer, const size_t length) override {
    const int count = file.read(buffer, length);
    if (count > 0) {
      sinceYield += static_cast<size_t>(count);
      if (sinceYield >= YIELD_EVERY_BYTES) {
        sinceYield = 0;
        vTaskDelay(1);
      }
    }
    return count;
  }

  bool seek(const uint32_t position) override { return file.seek(position); }

 private:
  HalFile& file;
  size_t sinceYield = 0;
};

// Gathers the index's small records into fewer SD writes.
class FileSink final : public Sink {
 public:
  explicit FileSink(HalFile& file) : file(file) {}

  bool write(const uint8_t* data, size_t length) override {
    while (length > 0) {
      const size_t chunk = std::min(length, sizeof(buffer) - used);
      memcpy(buffer + used, data, chunk);
      used += chunk;
      data += chunk;
      length -= chunk;
      if (used == sizeof(buffer) && !flush()) return false;
    }
    return true;
  }

  bool flush() {
    const bool ok = used == 0 || file.write(buffer, used) == used;
    used = 0;
    return ok;
  }

 private:
  HalFile& file;
  uint8_t buffer[128] = {};
  size_t used = 0;
};

class WordSink final : public Print {
 public:
  size_t write(const uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* data, const size_t size) override {
    counter.feed(data, size);
    sinceYield += size;
    if (sinceYield >= YIELD_EVERY_BYTES) {
      sinceYield = 0;
      vTaskDelay(1);
    }
    return size;
  }
  uint32_t words() const { return counter.words(); }

 private:
  WordCounter counter;
  size_t sinceYield = 0;
};

// Writes the index of `sidecar` to `path`, or an index without entries when `empty`.
Status writeIndexFile(HalFile& sidecar, const std::string& path, const SidecarStamp stamp, const bool empty) {
  HalFile out;
  if (!Storage.openFileForWrite("XRAY", path, out)) return Status::IoError;
  FileSink sink(out);
  Status status = Status::Ok;
  if (empty) {
    if (!writeEmptyIndex(sink, stamp)) status = Status::IoError;
  } else {
    FileSource in(sidecar);
    status = sidecar.seek(0) ? buildIndex(in, sink, stamp) : Status::IoError;
  }
  // A failed flush or close would leave a short index that answers fewer words.
  const bool stored = sink.flush() && out.close();
  return status == Status::Ok && !stored ? Status::IoError : status;
}

// Opens the index of `sidecar`, building it first when it is missing or stale.
bool openIndex(HalFile& sidecar, const std::string& path, HalFile& index) {
  // A sidecar replaced by one of the same size and time is not noticed: files written
  // by the device all carry the same time. Delete Cache drops the index.
  const SidecarStamp stamp{static_cast<uint32_t>(sidecar.fileSize()), sidecar.modificationTime()};
  if (Storage.exists(path.c_str()) && Storage.openFileForRead("XRAY", path, index)) {
    FileSource source(index);
    if (indexIsCurrent(source, stamp)) return true;
    index.close();
  }

  const std::string tmpPath = path + ".tmp";
  const unsigned long start = millis();
  Status status = writeIndexFile(sidecar, tmpPath, stamp, false);
  LOG_DBG("XRAY", "Indexed %u bytes in %lu ms (status %d)", static_cast<unsigned>(stamp.size), millis() - start,
          static_cast<int>(status));
  if (status == Status::WrongFormat || status == Status::Malformed) {
    LOG_ERR("XRAY", "Sidecar is not usable (status %d); X-Ray stays off for it", static_cast<int>(status));
    status = writeIndexFile(sidecar, tmpPath, stamp, true);
  }
  if (status != Status::Ok || !Storage.replaceFile(tmpPath.c_str(), path.c_str())) {
    LOG_ERR("XRAY", "Could not store %s (status %d)", path.c_str(), static_cast<int>(status));
    Storage.remove(tmpPath.c_str());
    return false;
  }
  return Storage.openFileForRead("XRAY", path, index);
}

bool readWordCounts(const std::string& path, const uint32_t book[2], uint32_t* counts, const size_t bytes) {
  HalFile file;
  if (!Storage.exists(path.c_str()) || !Storage.openFileForRead("XRAY", path, file)) return false;
  uint8_t header[WORDS_HEADER_BYTES];
  if (file.read(header, sizeof(header)) != static_cast<int>(sizeof(header))) return false;
  if (memcmp(header, WORDS_MAGIC, sizeof(WORDS_MAGIC)) != 0 || memcmp(header + 4, book, 8) != 0) return false;
  return file.read(counts, bytes) == static_cast<int>(bytes);
}

void saveWordCounts(const std::string& path, const uint32_t book[2], const uint32_t* counts, const size_t bytes) {
  HalFile file;
  if (!Storage.openFileForWrite("XRAY", path, file)) return;
  uint8_t header[WORDS_HEADER_BYTES];
  memcpy(header, WORDS_MAGIC, sizeof(WORDS_MAGIC));
  memcpy(header + 4, book, 8);
  if (file.write(header, sizeof(header)) == sizeof(header) && file.write(counts, bytes) == bytes) return;
  LOG_ERR("XRAY", "Could not store %s", path.c_str());
  file.close();
  Storage.remove(path.c_str());
}

// Words of every spine item, from the book cache or counted now.
bool loadWordCounts(const Epub& epub, uint32_t* counts, const int spineCount) {
  // The cached counts belong to a book with this many spine items of this total size.
  const uint32_t book[2] = {static_cast<uint32_t>(spineCount), static_cast<uint32_t>(epub.getBookSize())};
  const size_t bytes = static_cast<size_t>(spineCount) * sizeof(uint32_t);
  const std::string path = epub.getCachePath() + WORDS_FILE;
  if (readWordCounts(path, book, counts, bytes)) return true;

  const unsigned long start = millis();
  for (int i = 0; i < spineCount; ++i) {
    WordSink sink;
    if (!epub.readItemContentsToStream(epub.getSpineItem(i).href, sink, 4096)) {
      LOG_ERR("XRAY", "Could not count the words of spine item %d", i);
      return false;
    }
    counts[i] = sink.words();
    vTaskDelay(1);
  }
  LOG_DBG("XRAY", "Counted the words of %d spine items in %lu ms", spineCount, millis() - start);
  saveWordCounts(path, book, counts, bytes);
  return true;
}

// Percentage of the book's words up to the end of the page the reader is on, which is
// how the sidecar places its facts. False when it cannot be known: a guess could run
// ahead of the reader and show what the page has not reached.
bool readingPercent(const Epub& epub, const ReadingSpot& spot, float& percent) {
  const int spineCount = epub.getSpineItemsCount();
  if (spot.spineIndex < 0 || spot.spineIndex >= spineCount || spot.page < 0 || spot.pageCount <= 0) return false;
  // An estimated page count may be short of the real one, which would put the reader
  // further into the chapter than they are. Assume a longer chapter until it is exact.
  const int pageCount = spot.pageCountExact ? spot.pageCount : spot.pageCount + spot.pageCount / 4 + 1;
  const double pageShare = std::min(1.0, static_cast<double>(spot.page + 1) / pageCount);

  const size_t bytes = static_cast<size_t>(spineCount) * sizeof(uint32_t);
  auto counts = makeUniqueNoThrow<uint32_t[]>(spineCount);
  if (!counts) {
    LOG_ERR("XRAY", "OOM: word counts (%u bytes)", static_cast<unsigned>(bytes));
    return false;
  }
  if (!loadWordCounts(epub, counts.get(), spineCount)) return false;
  uint64_t before = 0;
  uint64_t total = 0;
  for (int i = 0; i < spineCount; ++i) {
    if (i < spot.spineIndex) before += counts[i];
    total += counts[i];
  }
  if (total == 0) return false;
  const double read = static_cast<double>(before) + static_cast<double>(counts[spot.spineIndex]) * pageShare;
  percent = static_cast<float>(read * 100.0 / static_cast<double>(total));
  return true;
}

}  // namespace

bool bookHasSidecar(const std::string& bookPath) { return Storage.exists(sidecarPath(bookPath).c_str()); }

void moveSidecar(const std::string& fromBookPath, const std::string& toBookPath) {
  const std::string from = sidecarPath(fromBookPath);
  const std::string to = sidecarPath(toBookPath);
  if (!Storage.exists(from.c_str())) return;
  if (Storage.exists(to.c_str()) || !Storage.rename(from.c_str(), to.c_str())) {
    LOG_ERR("XRAY", "Could not move the sidecar %s -> %s", from.c_str(), to.c_str());
  }
}

LookupResult lookUp(const Epub& epub, const ReadingSpot& spot, const std::string& selection, std::string& title,
                    std::string& html) {
  // The selection comes with the punctuation printed around it; a card that several
  // entries share takes the word as its title.
  const std::string_view word = trimWord(selection);
  const std::string path = sidecarPath(epub.getPath());
  HalFile sidecar;
  if (!Storage.exists(path.c_str()) || !Storage.openFileForRead("XRAY", path, sidecar)) return LookupResult::NoCard;
  const std::string indexPath = epub.getCachePath() + INDEX_FILE;
  HalFile index;
  if (!openIndex(sidecar, indexPath, index)) return LookupResult::Failed;

  FileSource indexSource(index);
  // Most lookups are ordinary words: answer those before paying for the position.
  if (!indexHasWord(indexSource, word)) return LookupResult::NoCard;

  float position = 0;
  if (!readingPercent(epub, spot, position)) {
    LOG_ERR("XRAY", "Reading position unknown; no card");
    return LookupResult::Failed;
  }
  char footer[64];
  snprintf(footer, sizeof(footer), tr(STR_XRAY_REVEALED), static_cast<int>(position));
  const CardLabels labels{tr(STR_XRAY_RELATIONSHIPS), tr(STR_XRAY_LAST_SEEN), footer};

  FileSource sidecarSource(sidecar);
  Card card;
  const Status status = buildCard(sidecarSource, indexSource, word, position, labels, card);
  if (status == Status::NotFound) return LookupResult::NoCard;
  if (status != Status::Ok) {
    LOG_ERR("XRAY", "Could not read the card (status %d)", static_cast<int>(status));
    if (status == Status::Malformed) {
      // The index points into another version of the sidecar: build it again next time.
      index.close();
      Storage.remove(indexPath.c_str());
    }
    return LookupResult::Failed;
  }
  title = std::move(card.title);
  html = std::move(card.html);
  return LookupResult::Card;
}

}  // namespace xray
