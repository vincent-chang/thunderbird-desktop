/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* MimeMultipartMixedCid handles the narrow case of a multipart/mixed message
   whose first part is the HTML body and whose later sibling parts are
   referenced from it by cid: URLs. Plain multipart/mixed does not support
   those references (multipart/related does), so the body is buffered while
   the other parts are parsed and replayed afterwards.

   Parts that the body references by cid: are held back, so they are only
   rendered where the body references them, and the body is replayed with the
   references rewritten to the parts' mailbox URLs. */

#include "mimemmixcid.h"

#include <string.h>

#include "mimehdrs.h"
#include "mimeleaf.h"
#include "mimemoz2.h"
#include "mozilla/ScopeExit.h"
#include "msgCore.h"
#include "nsMailHeaders.h"
#include "nsMimeStringResources.h"
#include "nsMimeTypes.h"
#include "nsString.h"
#include "plstr.h"
#include "prlog.h"
#include "prmem.h"

#define MIME_SUPERCLASS mimeMultipartMixedClass
MimeDefClass(MimeMultipartMixedCid, MimeMultipartMixedCidClass,
             mimeMultipartMixedCidClass, &MIME_SUPERCLASS);

static int MimeMultipartMixedCid_initialize(MimeObject*);
static void MimeMultipartMixedCid_finalize(MimeObject*);
static bool MimeMultipartMixedCid_output_child_p(MimeObject*, MimeObject*);
static int MimeMultipartMixedCid_parse_child_line(MimeObject*, const char*,
                                                  int32_t, bool);
static int MimeMultipartMixedCid_close_child(MimeObject*);
static int MimeMultipartMixedCid_parse_eof(MimeObject*, bool);

static int ReplayHead(MimeMultipartMixedCid* mix, bool substitute);

static int MimeMultipartMixedCidClassInitialize(MimeObjectClass* oclass) {
  MimeMultipartClass* mclass = (MimeMultipartClass*)oclass;

  oclass->initialize = MimeMultipartMixedCid_initialize;
  oclass->finalize = MimeMultipartMixedCid_finalize;
  oclass->parse_eof = MimeMultipartMixedCid_parse_eof;
  mclass->output_child_p = MimeMultipartMixedCid_output_child_p;
  mclass->parse_child_line = MimeMultipartMixedCid_parse_child_line;
  mclass->close_child = MimeMultipartMixedCid_close_child;

  PR_ASSERT(!oclass->class_initialized);
  return 0;
}

static int MimeMultipartMixedCid_initialize(MimeObject* obj) {
  MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)obj;

  int status = ((MimeObjectClass*)&MIME_SUPERCLASS)->initialize(obj);
  if (status < 0) return status;

  if (!mix->cid.Init(nullptr)) return MIME_OUT_OF_MEMORY;
  return 0;
}

static void MimeMultipartMixedCid_finalize(MimeObject* obj) {
  MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)obj;
  MimeContainer* cont = (MimeContainer*)obj;

  /* A deferred head is replayed while its buffers are still valid, including
     when parsing stopped before parse_eof was reached. The return value is
     intentionally ignored, as MimeMultipart_finalize also ignores parse_eof
     during teardown. */
  obj->clazz->parse_eof(obj, false);

  if (mix->headobj) {
    /* ReplayHead replaces the head in cont->children. If it is still listed
       (error paths), unlink it first so the container does not free it too. */
    for (int32_t i = 0; i < cont->nchildren; i++) {
      if (cont->children[i] == mix->headobj) {
        for (int32_t j = i + 1; j < cont->nchildren; j++) {
          cont->children[j - 1] = cont->children[j];
        }
        cont->children[--cont->nchildren] = nullptr;
        break;
      }
    }
    mime_free(mix->headobj);
    mix->headobj = nullptr;
  }

  if (mix->head_hdrs) {
    MimeHeaders_free(mix->head_hdrs);
    mix->head_hdrs = nullptr;
  }
  if (mix->head_buffer) {
    MimePartBufferDestroy(mix->head_buffer);
    mix->head_buffer = nullptr;
  }
  mix->cid.Destroy();

  ((MimeObjectClass*)&MIME_SUPERCLASS)->finalize(obj);
}

// Whether a content-type value is the text/html media type (parameters and
// ASCII case ignored).
static bool IsHtmlContentType(const char* content_type) {
  if (!content_type) return false;

  constexpr PRUint32 html_len = sizeof(TEXT_HTML) - 1;
  if (PL_strncasecmp(content_type, TEXT_HTML, html_len)) return false;

  char next = content_type[html_len];
  return next == '\0' || next == ';' || next == ' ' || next == '\t';
}

static bool HasAttachmentDisposition(MimeHeaders* hdrs) {
  char* disposition =
      hdrs ? MimeHeaders_get(hdrs, HEADER_CONTENT_DISPOSITION, true, false)
           : nullptr;
  bool is_attachment = disposition && !PL_strcasecmp(disposition, "attachment");
  PR_FREEIF(disposition);
  return is_attachment;
}

// The normalized "cid:..." key of a part's Content-ID header, matching what
// MimeCidMap::AddPart and the HTML scan produce, or an empty string when the
// part has no Content-ID.
static nsCString PartCidKey(MimeObject* part) {
  nsCString key;
  char* normalized = MimeCidContentIdKey(part);
  if (!normalized) return key;
  key.Assign(normalized);
  PR_Free(normalized);
  return key;
}

// Whether the part an <img> in the buffered head references by cid: starts the
// run of cid: parts that are held back until the head is replayed.
static bool IsCidTarget(MimeMultipartMixedCid* mix, MimeObject* child) {
  if (!mix->head_selected || mix->head_output_done) return false;
  if (!child->content_type ||
      PL_strncasecmp(child->content_type, "image/", 6)) {
    return false;
  }
  if (HasAttachmentDisposition(child->headers)) return false;

  nsCString key = PartCidKey(child);
  if (key.IsEmpty() || !mix->referenced_cids.Contains(key)) return false;

  // A part that repeats a cid: key already mapped is not a target; it stays a
  // normal part, so the reference keeps resolving to the first one.
  return !mix->cid.Lookup(key.get());
}

static bool MimeMultipartMixedCid_output_child_p(MimeObject* obj,
                                                 MimeObject* child) {
  MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)obj;
  MimeContainer* cont = (MimeContainer*)obj;

  bool should_output =
      ((MimeMultipartClass*)&MIME_SUPERCLASS)->output_child_p(obj, child);
  if (!should_output) return false;

  if (!mix->head_selected) {
    /* The head is the first part, and only when it looks like the body rather
       than an attachment. */
    if (cont->nchildren != 1 || !obj->options ||
        !IsHtmlContentType(child->content_type) ||
        HasAttachmentDisposition(child->headers)) {
      return should_output;
    }

    MimeHeaders* hdrs = MimeHeaders_copy(child->headers);
    MimePartBufferData* buffer = MimePartBufferCreate();
    if (!hdrs || !buffer) {
      // Fall back to the normal path rather than lose the part.
      if (hdrs) MimeHeaders_free(hdrs);
      if (buffer) MimePartBufferDestroy(buffer);
      return should_output;
    }

    mix->head_selected = true;
    mix->headobj = child;
    mix->head_hdrs = hdrs;
    mix->head_buffer = buffer;

    // Don't parse the head now; its content is buffered and replayed later.
    return false;
  }

  if (mix->head_output_done) return should_output;

  /* The parts right after the head are the ones it references. Any other part
     ends that run: replay the head in front of it, rewriting the cid:
     references if any part was held back. */
  if (IsCidTarget(mix, child) && mix->cid.AddPart(child, nullptr)) {
    mix->cid_targets.AppendElement(child);
    return false;
  }

  /* output_child_p cannot report an error, so a failed replay is only recorded
     (head_output_done stays false) and surfaced from parse_eof. */
  ReplayHead(mix, /*substitute=*/!mix->cid_targets.IsEmpty());
  return should_output;
}

static int MimeMultipartMixedCid_parse_child_line(MimeObject* obj,
                                                  const char* line,
                                                  int32_t length,
                                                  bool first_line_p) {
  MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)obj;
  MimeContainer* cont = (MimeContainer*)obj;

  if (mix->headobj && cont->nchildren > 0 &&
      cont->children[cont->nchildren - 1] == mix->headobj) {
    if (length <= 0) return 0;
    // Keep the original line endings so the replay reproduces the part.
    return MimePartBufferWrite(mix->head_buffer, line, length);
  }

  /* A held-back part is not parsed, but its size is still reported in the
     attachment list. */
  MimeObject* kid =
      cont->nchildren > 0 ? cont->children[cont->nchildren - 1] : nullptr;
  if (kid && !kid->output_p && mix->cid_targets.Contains(kid) &&
      mime_subclass_p(kid->clazz, (MimeObjectClass*)&mimeLeafClass)) {
    int32_t line_length = length;
    if (line_length > 0 && line[line_length - 1] == '\n') line_length--;
    if (line_length > 0 && line[line_length - 1] == '\r') line_length--;

    if (!first_line_p) {
      char newline[] = MSG_LINEBREAK;
      int status =
          MimeLeaf_parse_buffer_for_size(newline, MSG_LINEBREAK_LEN, kid);
      if (status < 0) return status;
    }
    return MimeLeaf_parse_buffer_for_size(line, line_length, kid);
  }

  return ((MimeMultipartClass*)&MIME_SUPERCLASS)
      ->parse_child_line(obj, line, length, first_line_p);
}

// Scans one chunk of decoded head content for cid: references.
static int ScanHeadChunk(const char* buf, int32_t size, MimeClosure closure) {
  MimeMultipartMixedCid* mix = closure.AsMimeMultipartMixedCid();
  if (!mix) return -1;
  return mix->cid.Process(buf, size, MimeCidMode::Collect, nullptr,
                          MimeClosure(), &mix->referenced_cids);
}

// Copies one chunk of the buffered head into the scratch buffer and scans it,
// decoding first when the head is encoded. Used as the MimePartBufferRead
// callback, so the whole head is never held in memory. MimePartBufferRead
// discards the callback status, so a failure is also recorded on the
// multipart.
static int FeedHeadChunk(const char* buf, int32_t size, MimeClosure closure) {
  MimeMultipartMixedCid* mix = closure.AsMimeMultipartMixedCid();
  if (!mix) return -1;

  mix->head_text.Assign(buf, size);

  int status;
  if (mix->scan_decoder) {
    // Decoders rewrite their input in place, so they only ever see the
    // scratch copy, never the buffered original that is replayed.
    status = MimeDecoderWrite(mix->scan_decoder, mix->head_text.BeginWriting(),
                              size, nullptr);
  } else {
    status = ScanHeadChunk(mix->head_text.get(), size, closure);
  }
  if (status < 0) mix->scan_status = status;
  return status;
}

static int ScanHeadForCidReferences(MimeMultipartMixedCid* mix) {
  if (!mix->head_buffer) return 0;

  MimeClosure closure(MimeClosure::isMimeMultipartMixedCid, mix);

  /* Create the decoder before reading, so each chunk is decoded as it is read
     instead of buffering the whole head. Decoders rewrite their input in
     place, so they must never see the buffer that is replayed. */
  char* encoding =
      MimeHeaders_get(mix->head_hdrs, HEADER_CONTENT_TRANSFER_ENCODING, true,
                      false);
  MimeDecoderData* decoder = nullptr;
  if (encoding && !PL_strcasecmp(encoding, ENCODING_BASE64)) {
    decoder = MimeB64DecoderInit(ScanHeadChunk, closure);
  } else if (encoding && !PL_strcasecmp(encoding, ENCODING_QUOTED_PRINTABLE)) {
    decoder = MimeQPDecoderInit(ScanHeadChunk, closure, mix->headobj);
  }
  PR_FREEIF(encoding);

  mix->scan_decoder = decoder;
  mix->scan_status = 0;

  int status = MimePartBufferRead(mix->head_buffer, FeedHeadChunk, closure);

  int destroy_status = 0;
  if (decoder) {
    destroy_status =
        MimeDecoderDestroy(decoder, status < 0 || mix->scan_status < 0);
  }
  mix->scan_decoder = nullptr;

  if (status >= 0) status = mix->scan_status;
  if (status >= 0) status = destroy_status;

  /* Process can stop inside a tag or a raw-text/comment region. Clear that
     state so a later pass does not resume it. */
  mix->cid.curtag_length = 0;
  mix->cid.rawtext_end = nullptr;
  mix->cid.rawtext_end_matched = 0;

  mix->head_text.Truncate(0);
  return status;
}

static int MimeMultipartMixedCid_close_child(MimeObject* obj) {
  MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)obj;
  MimeContainer* cont = (MimeContainer*)obj;

  bool closing_head =
      mix->headobj && !mix->head_output_done && cont->nchildren > 0 &&
      cont->children[cont->nchildren - 1] == mix->headobj;

  int status = ((MimeMultipartClass*)&MIME_SUPERCLASS)->close_child(obj);
  if (status < 0) return status;
  if (!closing_head) return status;

  if (mix->head_buffer) MimePartBufferClose(mix->head_buffer);
  mix->cid.img_only = true;

  status = ScanHeadForCidReferences(mix);
  if (status < 0) return status;

  /* If no sibling is referenced, the head can be replayed at its original
     position right away. Otherwise it waits until the referenced parts have
     been mapped, or until EOF. */
  if (mix->referenced_cids.IsEmpty()) {
    status = ReplayHead(mix, /*substitute=*/false);
  }
  return status;
}

static int MimeMultipartMixedCid_parse_eof(MimeObject* obj, bool abort_p) {
  MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)obj;

  int status = ((MimeObjectClass*)&MIME_SUPERCLASS)->parse_eof(obj, abort_p);
  if (status < 0) return status;

  /* An aborted parse never replays a deferred head; finalize() calls
     parse_eof(false), so a head still deferred at teardown replays then. */
  if (abort_p) return status;

  if (mix->headobj && !mix->head_output_done) {
    /* A mid-stream replay (from output_child_p) may have already written part
       of the head before failing. Replaying again would output that part twice,
       so surface the recorded chunk failure instead of retrying. */
    if (mix->replay_status < 0) {
      status = mix->replay_status;
    } else {
      status = ReplayHead(mix, /*substitute=*/!mix->cid_targets.IsEmpty());
    }
  }
  return status;
}

// Feeds one chunk of the buffered head to the replayed body. MimePartBufferRead
// discards the callback status, so a parse failure is also recorded on the
// multipart.
static int ReplayHeadChunk(const char* buf, int32_t size,
                           MimeClosure closure) {
  MimeObject* body = closure.AsMimeObject();
  if (!body) return -1;

  int status = body->clazz->parse_buffer(
      buf, size, MimeClosure(MimeClosure::isMimeObject, body));
  if (status < 0) {
    MimeMultipartMixedCid* mix = (MimeMultipartMixedCid*)body->parent;
    if (mix) mix->replay_status = status;
  }
  return status;
}

static int real_write(MimeMultipartMixedCid* mix, const char* buf,
                      int32_t size) {
  MimeClosure closure = mix->real_output_closure;
  if (!closure) closure = ((MimeObject*)mix)->options->stream_closure;
  return mix->real_output_fn(buf, size, closure);
}

static int WriteToRealOutput(const char* buf, int32_t size,
                             MimeClosure closure) {
  MimeMultipartMixedCid* mix = closure.AsMimeMultipartMixedCid();
  if (!mix) return -1;
  return real_write(mix, buf, size);
}

// Rewrites the cid: URLs of the replayed body to the mailbox part URLs of the
// sibling parts, but only inside <img> tags.
static int MimeMultipartMixedCid_write(const char* buf, int32_t size,
                                       MimeClosure closure) {
  MimeMultipartMixedCid* mix = closure.AsMimeMultipartMixedCid();
  if (!mix) return -1;

  mix->cid.img_only = true;
  return mix->cid.Process(buf, size, MimeCidMode::Substitute, WriteToRealOutput,
                          closure, nullptr);
}

static int ReplayHead(MimeMultipartMixedCid* mix, bool substitute) {
  MimeObject* obj = (MimeObject*)mix;
  MimeContainer* cont = (MimeContainer*)mix;

  if (!mix->headobj || !mix->head_buffer || mix->head_output_done) return 0;

  MimePartBufferClose(mix->head_buffer);

  char* ct = mix->head_hdrs ? MimeHeaders_get(mix->head_hdrs,
                                              HEADER_CONTENT_TYPE, true, false)
                            : nullptr;
  const char* dct = ((MimeMultipartClass*)obj->clazz)->default_part_type;

  mix->real_output_fn = obj->options->output_fn;
  mix->real_output_closure = obj->options->output_closure;
  auto restore_output = mozilla::MakeScopeExit([&] {
    obj->options->output_fn = mix->real_output_fn;
    obj->options->output_closure = mix->real_output_closure;
  });

  if (substitute) {
    obj->options->output_fn = MimeMultipartMixedCid_write;
    obj->options->output_closure =
        MimeClosure(MimeClosure::isMimeMultipartMixedCid, mix);
  }

  MimeObject* body = mime_create(((ct && *ct) ? ct : (dct ? dct : TEXT_HTML)),
                                 mix->head_hdrs, obj->options, false,
                                 mime_child_part_depth(obj));
  PR_FREEIF(ct);
  if (!body) {
    mix->replay_status = MIME_OUT_OF_MEMORY;
    return MIME_OUT_OF_MEMORY;
  }

  int32_t index = -1;
  for (int32_t i = 0; i < cont->nchildren; i++) {
    if (cont->children[i] == mix->headobj) {
      index = i;
      break;
    }
  }
  if (index < 0) {
    mime_free(body);
    mix->replay_status = -1;
    return -1;
  }

  cont->children[index] = body;
  body->parent = obj;
  body->options = obj->options;

  if (obj->options->notify_nested_bodies) {
    char* part_path = mime_part_address(body);
    if (part_path) {
      mimeEmitterAddHeaderField(obj->options, "x-jsemitter-part-path",
                                part_path);
      PR_Free(part_path);
    }
  }

  int status = body->clazz->parse_begin(body);
  if (status < 0) {
    mix->replay_status = status;
    return status;
  }

  /* Set after parse_begin, which MimeObject_parse_begin would otherwise
     overwrite. */
  body->dontShowAsAttachment =
      body->clazz->displayable_inline_p(body->clazz, body->headers);

  mix->replay_status = 0;
  status = MimePartBufferRead(mix->head_buffer, ReplayHeadChunk,
                              MimeClosure(MimeClosure::isMimeObject, body));
  if (status >= 0 && mix->replay_status < 0) status = mix->replay_status;
  if (status >= 0) status = body->clazz->parse_eof(body, false);
  if (status >= 0) status = body->clazz->parse_end(body, false);

  if (substitute) {
    /* Substitution marks the referenced parts as not to be shown as
       attachments, which is right for multipart/related. In multipart/mixed
       they stay in the attachment list, so undo that once the body is out. */
    for (MimeObject* target : mix->cid_targets) {
      target->dontShowAsAttachment = false;
    }
  }

  if (status >= 0) mix->head_output_done = true;
  if (status < 0) mix->replay_status = status;
  return status;
}

#undef MIME_SUPERCLASS
