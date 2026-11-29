/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef COMM_MAILNEWS_MIME_SRC_MIMECID_H_
#define COMM_MAILNEWS_MIME_SRC_MIMECID_H_

#include "mime_closure.h"
#include "modmimee.h"  // for MimeConverterOutputCallback
#include "nsString.h"
#include "nsTArray.h"
#include "plhash.h"

struct MimeObject;

/* A mailbox part URL that a cid: or Content-Location reference maps to, and
   the part object it belongs to. */
class MimeCidValue {
 public:
  MimeCidValue(MimeObject* obj, const char* url);
  ~MimeCidValue();

  MimeObject* m_obj;
  char* m_url;
};

/* Whether Process rewrites tags as it scans them (multipart/related) or just
   collects the cid: references found in them (to be resolved later). */
enum class MimeCidMode { Substitute, Collect };

/* Shared state and helpers for rewriting cid: references in HTML part output.
   Used by multipart/related (substitute as the head is written) and, later,
   by multipart/mixed (collect first, then substitute on replay). */
struct MimeCidMap {
  PLHashTable* hash = nullptr;
  char* base_url = nullptr;
  char* curtag = nullptr;
  int32_t curtag_max = 0;
  int32_t curtag_length = 0;
  const char* rawtext_end = nullptr;
  int32_t rawtext_end_matched = 0;
  bool is_part_in_hidden_alternative = false;
  bool img_only = false;

  bool Init(const char* base_url);
  void Destroy();
  bool AddPart(MimeObject* part, const char* location);
  MimeCidValue* Lookup(const char* key);
  bool AcceptPart(MimeObject* part);
  int Process(const char* buf, int32_t size, MimeCidMode mode,
              MimeConverterOutputCallback write_fn, MimeClosure closure,
              nsTArray<nsCString>* collected);
};

/* Returns the normalized "cid:<content-id>" key for a part's Content-ID
   header (surrounding angle brackets removed), or null when the part has no
   Content-ID. The caller frees the result with PR_Free. */
char* MimeCidContentIdKey(MimeObject* part);

/* Resolve relative_url against base_url, returning a newly allocated string.
   If base_url is null, returns a copy of relative_url. */
char* MakeAbsoluteURL(char* base_url, char* relative_url);

#endif  // COMM_MAILNEWS_MIME_SRC_MIMECID_H_
