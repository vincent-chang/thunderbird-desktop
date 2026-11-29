/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 * This Original Code has been modified by IBM Corporation. Modifications made
 * by IBM described herein are Copyright (c) International Business Machines
 * Corporation, 2000. Modifications to Mozilla code or documentation identified
 * per MPL Section 3.3
 *
 * Date             Modified by     Description of modification
 * 04/20/2000       IBM Corp.      OS/2 VisualAge build.
 */

/* Thoughts on how to implement this:

   = if the type of this multipart/related is not text/html, then treat
     it the same as multipart/mixed.

   = For each part in this multipart/related
     = if this part is not the "top" part
       = then save this part to a tmp file or a memory object,
         kind-of like what we do for multipart/alternative sub-parts.
         If this is an object we're blocked on (see below) send its data along.
     = else
       = emit this part (remember, it's of type text/html)
       = at some point, layout may load a URL for <IMG SRC="cid:xxxx">.
         we intercept that.
         = if one of our cached parts has that cid, return the data for it.
         = else, "block", the same way the image library blocks layout when it
           doesn't yet have the size of the image.
       = at some point, layout may load a URL for <IMG SRC="relative/yyy">.
         we need to intercept that too.
         = expand the URL, and compare it to our cached objects.
           if it matches, return it.
         = else block on it.

   = once we get to the end, if we have any sub-part references that we're
     still blocked on, map over them:
     = if they're cid: references, close them ("broken image" results.)
     = if they're URLs, then load them in the normal way.

  --------------------------------------------------

  Ok, that's fairly complicated.  How about an approach where we go through
  all the parts first, and don't emit until the end?

   = if the type of this multipart/related is not text/html, then treat
     it the same as multipart/mixed.

   = For each part in this multipart/related
       = save this part to a tmp file or a memory object,
         like what we do for multipart/alternative sub-parts.

   = Emit the "top" part (the text/html one)
     = intercept all calls to NET_GetURL, to allow us to rewrite the URL.
       (hook into netlib, or only into imglib's calls to GetURL?)
       (make sure we're behaving in a context-local way.)

       = when a URL is loaded, look through our cached parts for a match.
         = if we find one, map that URL to a "cid:" URL
         = else, let it load normally

     = at some point, layout may load a URL for <IMG SRC="cid:xxxx">.
       it will do this either because that's what was in the HTML, or because
       that's how we "rewrote" the URLs when we intercepted NET_GetURL.

       = if one of our cached parts has the requested cid, return the data
         for it.
       = else, generate a "broken image"

   = free all the cached data

  --------------------------------------------------

  How hard would be an approach where we rewrite the HTML?
  (Looks like it's not much easier, and might be more error-prone.)

   = if the type of this multipart/related is not text/html, then treat
     it the same as multipart/mixed.

   = For each part in this multipart/related
       = save this part to a tmp file or a memory object,
         like what we do for multipart/alternative sub-parts.

   = Parse the "top" part, and emit slightly different HTML:
     = for each <IMG SRC>, <IMG LOWSRC>, <A HREF>?  Any others?
       = look through our cached parts for a matching URL
         = if we find one, map that URL to a "cid:" URL
         = else, let it load normally

     = at some point, layout may load a URL for <IMG SRC="cid:xxxx">.
       = if one of our cached parts has the requested cid, return the data
         for it.
       = else, generate a "broken image"

   = free all the cached data
 */

#include "mimehdrs.h"

#include "mozilla/ScopeExit.h"
#include "nsCOMPtr.h"
#include "mimemrel.h"
#include "mimepbuf.h"
#include "mimemapl.h"
#include "mimeleaf.h"
#include "nsMailHeaders.h"
#include "prmem.h"
#include "prprf.h"
#include "prlog.h"
#include "mimemoz2.h"
#include "nsString.h"
#include "msgCore.h"
#include "nsMimeStringResources.h"
#include "nsMimeTypes.h"
#include "nsMsgUtils.h"
#include "nsMsgCompUtils.h"
#include <ctype.h>
#include <string.h>

#define MIME_SUPERCLASS mimeMultipartClass
MimeDefClass(MimeMultipartRelated, MimeMultipartRelatedClass,
             mimeMultipartRelatedClass, &MIME_SUPERCLASS);

static int MimeMultipartRelated_initialize(MimeObject* obj) {
  MimeMultipartRelated* relobj = (MimeMultipartRelated*)obj;
  char* base_url =
      MimeHeaders_get(obj->headers, HEADER_CONTENT_BASE, false, false);
  /* rhp: need this for supporting Content-Location */
  if (!base_url) {
    base_url =
        MimeHeaders_get(obj->headers, HEADER_CONTENT_LOCATION, false, false);
  }
  /* rhp: need this for supporting Content-Location */

  /* I used to have code here to test if the type was text/html.  Then I
     added multipart/alternative as being OK, too.  Then I found that the
     VCard spec seems to talk about having the first part of a
     multipart/related be an application/directory.  At that point, I decided
     to punt.  We handle anything as the first part, and stomp on the HTML it
     generates to adjust tags to point into the other parts.  This probably
     works out to something reasonable in most cases. */

  bool cid_ok = relobj->cid.Init(base_url);
  PR_FREEIF(base_url);
  if (!cid_ok) return MIME_OUT_OF_MEMORY;

  relobj->input_file_stream = nullptr;
  relobj->output_file_stream = nullptr;

  return ((MimeObjectClass*)&MIME_SUPERCLASS)->initialize(obj);
}

static void MimeMultipartRelated_finalize(MimeObject* obj) {
  MimeMultipartRelated* relobj = (MimeMultipartRelated*)obj;
  relobj->cid.Destroy();
  if (relobj->buffered_hdrs) {
    PR_FREEIF(relobj->buffered_hdrs->all_headers);
    PR_FREEIF(relobj->buffered_hdrs->heads);
    PR_FREEIF(relobj->buffered_hdrs);
  }
  PR_FREEIF(relobj->head_buffer);
  relobj->head_buffer_fp = 0;
  relobj->head_buffer_size = 0;

  if (relobj->input_file_stream) {
    relobj->input_file_stream->Close();
    relobj->input_file_stream = nullptr;
  }

  if (relobj->output_file_stream) {
    relobj->output_file_stream->Close();
    relobj->output_file_stream = nullptr;
  }

  if (relobj->file_buffer) {
    relobj->file_buffer->Remove(false);
    relobj->file_buffer = nullptr;
  }

  for (int i = 0; i < relobj->child_bufs_count; i++) {
    if (relobj->child_bufs[i]) MimePartBufferDestroy(relobj->child_bufs[i]);
    MimeHeaders_free(relobj->child_hdrs[i]);
  }
  PR_FREEIF(relobj->child_bufs);
  PR_FREEIF(relobj->child_hdrs);
  PR_FREEIF(relobj->child_objs);
  relobj->child_bufs_count = 0;

  if (relobj->headobj) {
    // In some error conditions when MimeMultipartRelated_parse_eof() isn't run
    // (for example, no temp disk space available to extract message parts),
    // the head object is also referenced as a child.
    // If we free it, we remove the child reference first ... or crash later :-(
    MimeContainer* cont = (MimeContainer*)relobj;
    for (int i = 0; i < cont->nchildren; i++) {
      if (cont->children[i] == relobj->headobj) {
        // Shift remaining children down.
        for (int j = i + 1; j < cont->nchildren; j++) {
          cont->children[j - 1] = cont->children[j];
        }
        cont->children[--cont->nchildren] = nullptr;
        break;
      }
    }

    mime_free(relobj->headobj);
    relobj->headobj = nullptr;
  }

  ((MimeObjectClass*)&MIME_SUPERCLASS)->finalize(obj);
}

static bool MimeStartParamExists(MimeObject* obj, MimeObject* child) {
  char* ct = MimeHeaders_get(obj->headers, HEADER_CONTENT_TYPE, false, false);
  char* st =
      (ct ? MimeHeaders_get_parameter(ct, HEADER_PARM_START, NULL, NULL) : 0);

  PR_FREEIF(ct);
  if (!st) return false;

  PR_FREEIF(st);
  return true;
}

static bool MimeThisIsStartPart(MimeObject* obj, MimeObject* child) {
  bool rval = false;
  char *ct, *st, *cst;

  ct = MimeHeaders_get(obj->headers, HEADER_CONTENT_TYPE, false, false);
  st = (ct ? MimeHeaders_get_parameter(ct, HEADER_PARM_START, NULL, NULL) : 0);

  PR_FREEIF(ct);
  if (!st) return false;

  // Strip angle brackets from the start parameter value per RFC 2387.
  char* stStripped = st;
  if (*stStripped == '<') {
    stStripped++;
    int stLen = strlen(stStripped);
    if (stLen > 0 && stStripped[stLen - 1] == '>') {
      stStripped[stLen - 1] = '\0';
    }
  }

  cst = MimeHeaders_get(child->headers, HEADER_CONTENT_ID, false, false);
  if (!cst)
    rval = false;
  else {
    char* tmp = cst;
    if (*tmp == '<') {
      int length;
      tmp++;
      length = strlen(tmp);
      if (length > 0 && tmp[length - 1] == '>') {
        tmp[length - 1] = '\0';
      }
    }

    rval = (!strcmp(stStripped, tmp));
  }

  PR_FREEIF(st);
  PR_FREEIF(cst);
  return rval;
}
/* rhp - gotta support the "start" parameter */

static bool MimeMultipartRelated_output_child_p(MimeObject* obj,
                                                MimeObject* child) {
  MimeMultipartRelated* relobj = (MimeMultipartRelated*)obj;

  if ((relobj->head_loaded) ||
      (MimeStartParamExists(obj, child) && !MimeThisIsStartPart(obj, child))) {
    /* This is a child part.  Just remember the mapping between the URL
       it represents and the part-URL to get it back. */

    char* location =
        MimeHeaders_get(child->headers, HEADER_CONTENT_LOCATION, false, false);
    if (!location) {
      char* tmp =
          MimeHeaders_get(child->headers, HEADER_CONTENT_ID, false, false);
      if (tmp) {
        char* tmp2 = tmp;
        if (*tmp2 == '<') {
          int length;
          tmp2++;
          length = strlen(tmp2);
          if (length > 0 && tmp2[length - 1] == '>') {
            tmp2[length - 1] = '\0';
          }
        }
        location = PR_smprintf("cid:%s", tmp2);
        PR_Free(tmp);
      }
    }

    if (!location) {
      // Without Content-ID or Content-Location this part is unreachable via
      // cid: rewriting. Output it as a normal attachment so data is not
      // silently discarded.
      return true;
    }

    relobj->cid.AddPart(child, location);
    PR_Free(location);
  } else {
    /* Ah-hah!  We're the head object.  */
    relobj->head_loaded = true;
    relobj->headobj = child;
    relobj->buffered_hdrs = MimeHeaders_copy(child->headers);
    char* base_url =
        MimeHeaders_get(child->headers, HEADER_CONTENT_BASE, false, false);
    if (!base_url) {
      base_url = MimeHeaders_get(child->headers, HEADER_CONTENT_LOCATION, false,
                                 false);
    }

    if (base_url) {
      /* If the head object has a base_url associated with it, use
         that instead of any base_url that may have been associated
         with the multipart/related. */
      PR_FREEIF(relobj->cid.base_url);
      nsCOMPtr<nsIURI> url;
      nsresult rv = nsMimeNewURI(getter_AddRefs(url), base_url, nullptr);
      if (NS_SUCCEEDED(rv)) {
        relobj->cid.base_url = base_url;
      }
    }
  }
  if (obj->options && !obj->options->write_html_p &&
      !obj->options->decompose_file_p) {
    return true;
  }

  // Don't actually parse this child; we'll handle all that at eof time.
  return false;
}

static int MimeMultipartRelated_parse_child_line(MimeObject* obj,
                                                 const char* line,
                                                 int32_t length,
                                                 bool first_line_p) {
  MimeContainer* cont = (MimeContainer*)obj;
  MimeMultipartRelated* relobj = (MimeMultipartRelated*)obj;
  MimeObject* kid;

  if (obj->options && !obj->options->write_html_p &&
      !obj->options->decompose_file_p) {
    /* Oh, just go do the normal thing... */
    return ((MimeMultipartClass*)&MIME_SUPERCLASS)
        ->parse_child_line(obj, line, length, first_line_p);
  }

  PR_ASSERT(cont->nchildren > 0);
  if (cont->nchildren <= 0) return -1;
  kid = cont->children[cont->nchildren - 1];
  PR_ASSERT(kid);
  if (!kid) return -1;

  if (kid != relobj->headobj) {
    // Hidden related parts may later surface as attachments; keep decoded
    // sizes.
    if (!kid->output_p &&
        mime_subclass_p(kid->clazz, (MimeObjectClass*)&mimeLeafClass)) {
      int32_t lineLength = length;
      if (lineLength > 0 && line[lineLength - 1] == '\n') lineLength--;
      if (lineLength > 0 && line[lineLength - 1] == '\r') lineLength--;

      if (!first_line_p) {
        char nl[] = MSG_LINEBREAK;
        int status = MimeLeaf_parse_buffer_for_size(nl, MSG_LINEBREAK_LEN, kid);
        if (status < 0) return status;
      }

      int status = MimeLeaf_parse_buffer_for_size(line, lineLength, kid);
      if (status < 0) return status;
    }

    // In decompose mode, buffer non-head child content so we can replay it
    // in parse_eof for parts the reader decides are visible attachments.
    if (obj->options && obj->options->decompose_file_p) {
      int idx = cont->nchildren - 1;
      if (idx >= relobj->child_bufs_count) {
        int oldcount = relobj->child_bufs_count;
        int newcount = idx + 1;
        auto newHdrs =
            (MimeHeaders**)PR_Malloc(newcount * sizeof(MimeHeaders*));
        auto newBufs = (MimePartBufferData**)PR_Malloc(
            newcount * sizeof(MimePartBufferData*));
        auto newObjs = (MimeObject**)PR_Malloc(newcount * sizeof(MimeObject*));
        if (!newHdrs || !newBufs || !newObjs) {
          PR_FREEIF(newHdrs);
          PR_FREEIF(newBufs);
          PR_FREEIF(newObjs);
          return MIME_OUT_OF_MEMORY;
        }
        for (int i = 0; i < oldcount; i++) {
          newHdrs[i] = relobj->child_hdrs[i];
          newBufs[i] = relobj->child_bufs[i];
          newObjs[i] = relobj->child_objs[i];
        }
        for (int i = oldcount; i < newcount; i++) {
          newHdrs[i] = nullptr;
          newBufs[i] = nullptr;
          newObjs[i] = nullptr;
        }
        PR_FREEIF(relobj->child_hdrs);
        PR_FREEIF(relobj->child_bufs);
        PR_FREEIF(relobj->child_objs);
        relobj->child_hdrs = newHdrs;
        relobj->child_bufs = newBufs;
        relobj->child_objs = newObjs;
        relobj->child_bufs_count = newcount;
      }
      if (!relobj->child_bufs[idx]) {
        relobj->child_bufs[idx] = MimePartBufferCreate();
        relobj->child_hdrs[idx] = MimeHeaders_copy(kid->headers);
        relobj->child_objs[idx] = kid;
      }
      return MimePartBufferWrite(relobj->child_bufs[idx], line, length);
    }
    if (kid->output_p)
      return ((MimeMultipartClass*)&MIME_SUPERCLASS)
          ->parse_child_line(obj, line, length, first_line_p);
    return 0;
  }

  /* Buffer this up (###tw much code duplication from mimemalt.c) */
  /* If we don't yet have a buffer (either memory or file) try and make a
     memory buffer. */
  if (!relobj->head_buffer && !relobj->file_buffer) {
    int target_size = 1024 * 50; /* try for 50k */
    while (target_size > 0) {
      relobj->head_buffer = (char*)PR_MALLOC(target_size);
      if (relobj->head_buffer) break; /* got it! */
      target_size -= (1024 * 5);      /* decrease it and try again */
    }

    if (relobj->head_buffer) {
      relobj->head_buffer_size = target_size;
    } else {
      relobj->head_buffer_size = 0;
    }

    relobj->head_buffer_fp = 0;
  }

  nsresult rv;
  /* Ok, if at this point we still don't have either kind of buffer, try and
     make a file buffer. */
  if (!relobj->head_buffer && !relobj->file_buffer) {
    nsCOMPtr<nsIFile> file;
    rv = nsMsgCreateTempFile("nsma", getter_AddRefs(file));
    NS_ENSURE_SUCCESS(rv, -1);
    relobj->file_buffer = file;

    rv = MsgNewBufferedFileOutputStream(
        getter_AddRefs(relobj->output_file_stream), relobj->file_buffer,
        PR_WRONLY | PR_CREATE_FILE, 00600);
    NS_ENSURE_SUCCESS(rv, -1);
  }

  PR_ASSERT(relobj->head_buffer || relobj->output_file_stream);

  /* If this line will fit in the memory buffer, put it there.
   */
  if (relobj->head_buffer &&
      relobj->head_buffer_fp + length < relobj->head_buffer_size) {
    memcpy(relobj->head_buffer + relobj->head_buffer_fp, line, length);
    relobj->head_buffer_fp += length;
  } else {
    /* Otherwise it won't fit; write it to the file instead. */

    /* If the file isn't open yet, open it, and dump the memory buffer
       to it. */
    if (!relobj->output_file_stream) {
      if (!relobj->file_buffer) {
        nsCOMPtr<nsIFile> file;
        rv = nsMsgCreateTempFile("nsma", getter_AddRefs(file));
        NS_ENSURE_SUCCESS(rv, -1);
        relobj->file_buffer = file;
      }

      nsresult rv = MsgNewBufferedFileOutputStream(
          getter_AddRefs(relobj->output_file_stream), relobj->file_buffer,
          PR_WRONLY | PR_CREATE_FILE, 00600);
      NS_ENSURE_SUCCESS(rv, -1);

      if (relobj->head_buffer && relobj->head_buffer_fp) {
        uint32_t bytesWritten;
        rv = relobj->output_file_stream->Write(
            relobj->head_buffer, relobj->head_buffer_fp, &bytesWritten);
        if (NS_FAILED(rv) || (bytesWritten < relobj->head_buffer_fp))
          return MIME_UNABLE_TO_OPEN_TMP_FILE;
      }

      PR_FREEIF(relobj->head_buffer);
      relobj->head_buffer_fp = 0;
      relobj->head_buffer_size = 0;
    }

    /* Dump this line to the file. */
    uint32_t bytesWritten;
    rv = relobj->output_file_stream->Write(line, length, &bytesWritten);
    if ((int32_t)bytesWritten < length || NS_FAILED(rv))
      return MIME_UNABLE_TO_OPEN_TMP_FILE;
  }

  return 0;
}

static int real_write(MimeMultipartRelated* relobj, const char* buf,
                      int32_t size) {
  MimeObject* obj = (MimeObject*)relobj;
  MimeClosure closure = relobj->real_output_closure;

  if (obj->options && obj->options->decompose_file_p &&
      obj->options->decompose_file_output_fn) {
    // the buf here has already been decoded, but we want to use general output
    // functions here that permit decoded or encoded input, using the closure
    // to tell the difference. We'll temporarily disable the closure's decoder,
    // then restore it when we are done. Not sure if we shouldn't just turn it
    // off permanently though.

    mime_draft_data* mdd = obj->options->stream_closure.AsMimeDraftData();
    if (!mdd) {
      return -1;
    }

    MimeDecoderData* old_decoder_data = mdd->decoder_data;
    mdd->decoder_data = nullptr;
    int status = obj->options->decompose_file_output_fn(
        buf, size, MimeClosure(MimeClosure::isMimeDraftData, mdd));
    mdd->decoder_data = old_decoder_data;
    return status;
  } else {
    if (!closure) {
      MimeObject* lobj = (MimeObject*)relobj;
      closure = lobj->options->stream_closure;
    }
    return relobj->real_output_fn(buf, size, closure);
  }
}

static int mime_multipart_related_real_write(const char* buf, int32_t size,
                                             MimeClosure closure) {
  MimeMultipartRelated* relobj = closure.AsMimeMultipartRelated();
  if (!relobj) return -1;
  return real_write(relobj, buf, size);
}

static int mime_multipart_related_output_fn(const char* buf, int32_t size,
                                            MimeClosure stream_closure) {
  MimeMultipartRelated* relobj = stream_closure.AsMimeMultipartRelated();
  if (!relobj) {
    return -1;
  }

  return relobj->cid.Process(buf, size, MimeCidMode::Substitute,
                             mime_multipart_related_real_write, stream_closure,
                             nullptr);
}

static int MimeMultipartRelated_parse_eof(MimeObject* obj, bool abort_p) {
  /* OK, all the necessary data has been collected.  We now have to spew out
     the HTML.  We let it go through all the normal mechanisms (which
     includes content-encoding handling), and intercept the output data to do
     translation of the tags.  Whee. */
  MimeMultipartRelated* relobj = (MimeMultipartRelated*)obj;
  MimeContainer* cont = (MimeContainer*)obj;
  int status = 0;
  MimeObject* body;
  char* ct;
  const char* dct;

  status = ((MimeObjectClass*)&MIME_SUPERCLASS)->parse_eof(obj, abort_p);
  if (status < 0) return status;

  if (!relobj->headobj) return 0;

  ct =
      (relobj->buffered_hdrs ? MimeHeaders_get(relobj->buffered_hdrs,
                                               HEADER_CONTENT_TYPE, true, false)
                             : 0);
  dct = (((MimeMultipartClass*)obj->clazz)->default_part_type);

  relobj->real_output_fn = obj->options->output_fn;
  relobj->real_output_closure = obj->options->output_closure;
  auto restoreOutput = mozilla::MakeScopeExit([&] {
    obj->options->output_fn = relobj->real_output_fn;
    obj->options->output_closure = relobj->real_output_closure;
  });

  obj->options->output_fn = mime_multipart_related_output_fn;
  obj->options->output_closure =
      MimeClosure(MimeClosure::isMimeMultipartRelated, relobj);

  body = mime_create(((ct && *ct) ? ct : (dct ? dct : TEXT_HTML)),
                     relobj->buffered_hdrs, obj->options, false,
                     mime_child_part_depth(obj));

  PR_FREEIF(ct);
  if (!body) {
    status = MIME_OUT_OF_MEMORY;
    return status;
  }
  // replace the existing head object with the new object
  for (int iChild = 0; iChild < cont->nchildren; iChild++) {
    if (cont->children[iChild] == relobj->headobj) {
      // cleanup of the headobj is performed explicitly in our finalizer now
      //  that it does not get cleaned up as a child.
      cont->children[iChild] = body;
      body->parent = obj;
      body->options = obj->options;
    }
  }

  if (!body->parent) {
    NS_WARNING("unexpected mime multipart related structure");
    return status;
  }

  body->dontShowAsAttachment =
      body->clazz->displayable_inline_p(body->clazz, body->headers);

  if (obj->options && obj->options->decompose_file_p &&
      obj->options->decompose_file_init_fn &&
      (relobj->file_buffer || relobj->head_buffer)) {
    status = obj->options->decompose_file_init_fn(obj->options->stream_closure,
                                                  relobj->buffered_hdrs);
    if (status < 0) return status;
  }

  /* if the emitter wants to know about nested bodies, then it needs
     to know that we jumped back to this body part. */
  if (obj->options->notify_nested_bodies) {
    char* part_path = mime_part_address(body);
    if (part_path) {
      mimeEmitterAddHeaderField(obj->options, "x-jsemitter-part-path",
                                part_path);
      PR_Free(part_path);
    }
  }

  /* Now that we've added this new object to our list of children,
     start its parser going. */
  status = body->clazz->parse_begin(body);
  if (status < 0) return status;

  if (relobj->head_buffer) {
    /* Read it out of memory. */
    PR_ASSERT(!relobj->file_buffer && !relobj->input_file_stream);

    status =
        body->clazz->parse_buffer(relobj->head_buffer, relobj->head_buffer_fp,
                                  MimeClosure(MimeClosure::isMimeObject, body));
  } else if (relobj->file_buffer) {
    /* Read it off disk. */
    char* buf;

    PR_ASSERT(relobj->head_buffer_size == 0 && relobj->head_buffer_fp == 0);
    PR_ASSERT(relobj->file_buffer);
    if (!relobj->file_buffer) {
      status = -1;
      return status;
    }

    buf = (char*)PR_MALLOC(FILE_IO_BUFFER_SIZE);
    if (!buf) {
      status = MIME_OUT_OF_MEMORY;
      return status;
    }
    auto freeBuffer = mozilla::MakeScopeExit([buf] { PR_Free(buf); });

    // First, close the output file to open the input file!
    if (relobj->output_file_stream) relobj->output_file_stream->Close();

    nsresult rv = NS_NewLocalFileInputStream(
        getter_AddRefs(relobj->input_file_stream), relobj->file_buffer);
    if (NS_FAILED(rv)) {
      status = MIME_UNABLE_TO_OPEN_TMP_FILE;
      return status;
    }

    while (1) {
      uint32_t bytesRead = 0;
      rv = relobj->input_file_stream->Read(buf, FILE_IO_BUFFER_SIZE - 1,
                                           &bytesRead);
      if (NS_FAILED(rv) || !bytesRead) {
        status = NS_FAILED(rv) ? -1 : 0;
        break;
      } else {
        /* It would be really nice to be able to yield here, and let
           some user events and other input sources get processed.
           Oh well. */

        status = body->clazz->parse_buffer(
            buf, bytesRead, MimeClosure(MimeClosure::isMimeObject, body));
        if (status < 0) break;
      }
    }
  }

  if (status < 0) return status;

  /* Done parsing. */
  status = body->clazz->parse_eof(body, false);
  if (status < 0) return status;
  status = body->clazz->parse_end(body, false);
  if (status < 0) return status;

  // Close the head part's decompose stream before replaying children,
  // because decompose_init_count is a nesting counter and each child
  // needs its own top-level init/output/close cycle.
  if (obj->options && obj->options->decompose_file_p &&
      obj->options->decompose_file_close_fn &&
      (relobj->file_buffer || relobj->head_buffer)) {
    status =
        obj->options->decompose_file_close_fn(obj->options->stream_closure);
    if (status < 0) return status;
  }

  // After replaying the head, attachment visibility for related children is
  // finalized. Replay buffered non-head children only for parts that would
  // still be displayed as attachments in the viewer.
  if (obj->options && obj->options->decompose_file_p &&
      obj->options->decompose_file_init_fn &&
      obj->options->decompose_file_output_fn &&
      obj->options->decompose_file_close_fn) {
    for (int i = 0; i < relobj->child_bufs_count; i++) {
      if (!relobj->child_bufs[i] || !relobj->child_objs[i]) continue;
      if (relobj->child_objs[i]->dontShowAsAttachment) continue;

      MimePartBufferClose(relobj->child_bufs[i]);

      status = obj->options->decompose_file_init_fn(
          obj->options->stream_closure, relobj->child_hdrs[i]);
      if (status < 0) return status;

      status = MimePartBufferRead(relobj->child_bufs[i],
                                  obj->options->decompose_file_output_fn,
                                  obj->options->stream_closure);
      if (status < 0) return status;

      status =
          obj->options->decompose_file_close_fn(obj->options->stream_closure);
      if (status < 0) return status;
    }
  }

  return status;
}

static int MimeMultipartRelatedClassInitialize(MimeObjectClass* oclass) {
  MimeMultipartClass* mclass = (MimeMultipartClass*)oclass;
  PR_ASSERT(!oclass->class_initialized);
  oclass->initialize = MimeMultipartRelated_initialize;
  oclass->finalize = MimeMultipartRelated_finalize;
  oclass->parse_eof = MimeMultipartRelated_parse_eof;
  mclass->output_child_p = MimeMultipartRelated_output_child_p;
  mclass->parse_child_line = MimeMultipartRelated_parse_child_line;
  return 0;
}

#undef MIME_SUPERCLASS
