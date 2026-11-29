/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef COMM_MAILNEWS_MIME_SRC_MIMEMMIXCID_H_
#define COMM_MAILNEWS_MIME_SRC_MIMEMMIXCID_H_

#include "mimecid.h"
#include "mimemmix.h"
#include "mimepbuf.h"
#include "modmimee.h"
#include "nsString.h"
#include "nsTArray.h"

struct MimeHeaders;

/* The MimeMultipartMixedCid class is a multipart/mixed subclass that resolves
   cid: URLs referencing sibling parts, which plain multipart/mixed does not
   support. The HTML body (the first part) is buffered until the parts that
   follow it have been parsed, then replayed. */

typedef struct MimeMultipartMixedCidClass MimeMultipartMixedCidClass;
typedef struct MimeMultipartMixedCid MimeMultipartMixedCid;

struct MimeMultipartMixedCidClass {
  MimeMultipartMixedClass mixed;
};

extern "C" MimeMultipartMixedCidClass mimeMultipartMixedCidClass;

struct MimeMultipartMixedCid {
  MimeMultipartMixed mixed;

  MimeObject* headobj = nullptr;
  MimeHeaders* head_hdrs = nullptr;
  MimePartBufferData* head_buffer = nullptr;
  MimeCidMap cid;
  MimeConverterOutputCallback real_output_fn = nullptr;
  MimeClosure real_output_closure;

  bool head_selected = false;
  bool head_output_done = false;

  // Status of the last head replay chunk. MimePartBufferRead always returns 0,
  // so it would otherwise hide a failed parse_buffer.
  int replay_status = 0;

  nsTArray<nsCString> referenced_cids;
  nsTArray<MimeObject*> cid_targets;

  // Scratch copy of the buffered head content, used to scan for cid:
  // references so the buffered original stays intact for replay. It lives in
  // the object because the MimePartBufferRead callback can only reach it
  // through the MimeClosure.
  nsCString head_text;
};

#define MimeMultipartMixedCidClassInitializer(ITYPE, CSUPER) \
  {MimeMultipartMixedClassInitializer(ITYPE, CSUPER)}

#endif  // COMM_MAILNEWS_MIME_SRC_MIMEMMIXCID_H_
