#pragma once

#include <Epub/Page.h>
#include <I18n.h>

#include <memory>
#include <string>

#include "activities/Activity.h"
#include "util/Dictionary.h"
#include "vocabulary/VocabularyStore.h"
#include "xray/XRayBook.h"

class Epub;

// Controller for dictionary lookup: renders the background page, runs the
// lookup against the active StarDict dictionary, and either opens
// DictionaryDefinitionActivity or displays a status popup (Looking up,
// Indexing, Not found, Error). A book with an X-Ray sidecar is asked first.
class DictionaryWordSelectActivity final : public Activity {
 public:
  explicit DictionaryWordSelectActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                        std::unique_ptr<Page> page, int marginLeft, int marginTop,
                                        std::string lookupText = {}, VocabularyContext vocabulary = {})
      : Activity("DictionaryWordSelect", renderer, mappedInput),
        page(std::move(page)),
        marginLeft(marginLeft),
        marginTop(marginTop),
        lookupText(std::move(lookupText)),
        vocabulary(std::move(vocabulary)) {}

  // Look the text up in the book's X-Ray sidecar before the dictionary.
  void enableXRay(std::shared_ptr<Epub> epub, const xray::ReadingSpot& spot) {
    xrayEpub = std::move(epub);
    xraySpot = spot;
  }

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Popup : uint8_t { None, Busy, NotFound, Error };

  void performLookup();
  bool showXRayCard();

  std::unique_ptr<Page> page;
  const int marginLeft;
  const int marginTop;
  int fontId = 0;

  std::string lookupText;
  VocabularyContext vocabulary;
  bool lookupPending = false;
  Dictionary dict;
  bool dictOpenAttempted = false;
  bool dictOpenOk = false;
  bool dictNeedsIndex = false;

  // Set until the sidecar has been asked; the dictionary answers from then on.
  std::shared_ptr<Epub> xrayEpub;
  xray::ReadingSpot xraySpot;
  // Set by the X-Ray card when the reader asks for the dictionary's entry instead.
  bool dictionaryRequested = false;

  Popup popup = Popup::None;
  StrId popupMsg = StrId::STR_DICT_NOT_FOUND;
  unsigned long popupTime = 0;
};
