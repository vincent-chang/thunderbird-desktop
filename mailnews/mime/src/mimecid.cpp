/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mimecid.h"

#include <algorithm>
#include <string.h>

#include "mozilla/CheckedInt.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/TextUtils.h"
#include "nsCOMPtr.h"
#include "nsString.h"

#include "mimehdrs.h"
#include "mimei.h"
#include "mimemapl.h"
#include "mimeobj.h"
#include "mimemoz2.h"
#include "msgCore.h"
#include "nsMailHeaders.h"
#include "nsMimeStringResources.h"
#include "nsMsgUtils.h"
#include "plstr.h"
#include "prlog.h"
#include "prmem.h"
#include "prprf.h"

#define ISHEX(c)                                               \
  (((c) >= '0' && (c) <= '9') || ((c) >= 'a' && (c) <= 'f') || \
   ((c) >= 'A' && (c) <= 'F'))
#define NONHEX(c) (!ISHEX(c))

MimeCidValue::MimeCidValue(MimeObject* obj, const char* url) {
  m_obj = obj;
  m_url = strdup(url);
}

MimeCidValue::~MimeCidValue() {
  if (m_url) PR_Free((void*)m_url);
}

static int MimeCidMap_nukehash(PLHashEntry* table, int indx, void* arg) {
  if (table->key) PR_Free((char*)table->key);

  if (table->value) delete (MimeCidValue*)table->value;

  return HT_ENUMERATE_NEXT; /* XP_Maphash will continue traversing the hash */
}

void MimeCidMap::Destroy() {
  PR_FREEIF(base_url);
  base_url = nullptr;
  PR_FREEIF(curtag);
  curtag = nullptr;
  curtag_max = 0;
  curtag_length = 0;
  rawtext_end = nullptr;
  rawtext_end_matched = 0;
  is_part_in_hidden_alternative = false;
  img_only = false;
  if (hash) {
    PL_HashTableEnumerateEntries(hash, MimeCidMap_nukehash, nullptr);
    PL_HashTableDestroy(hash);
    hash = nullptr;
  }
}

bool MimeCidMap::Init(const char* base_url) {
  // Duplicate before Destroy() so that Init(this->base_url) is safe: Destroy()
  // frees the current member.
  char* new_base_url = base_url ? strdup(base_url) : nullptr;
  if (base_url && !new_base_url) return false;

  Destroy();
  this->base_url = new_base_url;

  hash = PL_NewHashTable(20, PL_HashString, PL_CompareStrings, PL_CompareValues,
                         (PLHashAllocOps*)nullptr, nullptr);
  if (!hash) {
    PR_FREEIF(this->base_url);
    this->base_url = nullptr;
    return false;
  }
  return true;
}

MimeCidValue* MimeCidMap::Lookup(const char* key) {
  if (!hash || !key) return nullptr;
  return (MimeCidValue*)PL_HashTableLookup(hash, key);
}

bool MimeCidMap::AcceptPart(MimeObject* part) {
  if (!part) return false;

  /* before accepting it as a valid related part, make sure we
     are able to display it inline as an embedded object. Else just ignore
     it, that will prevent any bad surprise... */
  MimeObjectClass* clazz =
      mime_find_class(part->content_type, part->headers, part->options, false,
                      nullptr);
  if (clazz ? clazz->displayable_inline_p(clazz, part->headers) : false)
    return true;

  /* ...but we always accept it if it's referenced by an anchor */
  return (curtag && curtag_length >= 3 &&
          (curtag[1] == 'A' || curtag[1] == 'a') && IS_SPACE(curtag[2]));
}

char* MakeAbsoluteURL(char* base_url, char* relative_url) {
  char* retString = nullptr;
  nsIURI* base = nullptr;
  nsIURI* url = nullptr;
  auto releaseUris = mozilla::MakeScopeExit([&] {
    NS_IF_RELEASE(url);
    NS_IF_RELEASE(base);
  });

  // if either is NULL, just return the relative if safe...
  if (!base_url || !relative_url) {
    if (!relative_url) return nullptr;

    NS_MsgSACopy(&retString, relative_url);
    return retString;
  }

  nsresult err = nsMimeNewURI(&base, base_url, nullptr);
  if (NS_FAILED(err)) return nullptr;

  nsAutoCString spec;

  err = nsMimeNewURI(&url, relative_url, base);
  if (NS_FAILED(err)) return nullptr;

  err = url->GetSpec(spec);
  if (NS_FAILED(err)) {
    return nullptr;
  }
  retString = ToNewCString(spec);

  return retString;
}

static char* escape_unescaped_percents(const char* incomingURL) {
  const char* inC;
  char* outC;
  char* result = (char*)PR_Malloc(strlen(incomingURL) * 3 + 1);

  if (result) {
    for (inC = incomingURL, outC = result; *inC != '\0'; inC++) {
      if (*inC == '%') {
        /* Check if either of the next two characters are non-hex. */
        if (!*(inC + 1) || NONHEX(*(inC + 1)) || !*(inC + 2) ||
            NONHEX(*(inC + 2))) {
          /* Hex characters don't follow, escape the
             percent char */
          *outC++ = '%';
          *outC++ = '2';
          *outC++ = '5';
        } else {
          /* Hex characters follow, so assume the percent
             is escaping something else */
          *outC++ = *inC;
        }
      } else
        *outC++ = *inC;
    }
    *outC = '\0';
  }

  return result;
}

#undef ISHEX
#undef NONHEX

/* This routine is only necessary because the mailbox URL fed to us
   by the winfe can contain spaces and '>'s in it. It's a hack. */
static char* escape_for_mrel_subst(char* inURL) {
  char *output, *inC, *outC, *temp;

  int size = strlen(inURL) + 1;

  for (inC = inURL; *inC; inC++)
    if ((*inC == ' ') || (*inC == '>'))
      size += 2; /* space -> '%20', '>' -> '%3E', etc. */

  output = (char*)PR_MALLOC(size);
  if (output) {
    /* Walk through the source string, copying all chars
      except for spaces, which get escaped. */
    inC = inURL;
    outC = output;
    while (*inC) {
      if (*inC == ' ') {
        *outC++ = '%';
        *outC++ = '2';
        *outC++ = '0';
      } else if (*inC == '>') {
        *outC++ = '%';
        *outC++ = '3';
        *outC++ = 'E';
      } else
        *outC++ = *inC;

      inC++;
    }
    *outC = '\0';

    temp = escape_unescaped_percents(output);
    if (temp) {
      PR_FREEIF(output);
      output = temp;
    }
  }
  return output;
}

// Returns the normalized "cid:..." key for a part's Content-ID, with any
// surrounding angle brackets removed, or null when the part has no Content-ID.
static char* ContentIdToCidKey(MimeObject* part) {
  char* tmp = MimeHeaders_get(part->headers, HEADER_CONTENT_ID, false, false);
  if (!tmp) return nullptr;

  char* tmp2 = tmp;
  if (*tmp2 == '<') {
    int length;
    tmp2++;
    length = strlen(tmp2);
    if (length > 0 && tmp2[length - 1] == '>') {
      tmp2[length - 1] = '\0';
    }
  }
  char* key = PR_smprintf("cid:%s", tmp2);
  PR_Free(tmp);
  return key;
}

// Builds the mailbox part URL (with filename and escaping) for a part, or null
// when no part number can be determined. The caller frees the result.
static char* BuildPartUrl(MimeObject* part) {
  MimeDisplayOptions* options = part->options;

  nsAutoCString partnum;
  nsAutoCString imappartnum;
  partnum.Adopt(mime_part_address(part));
  if (partnum.IsEmpty()) return nullptr;

  if (options->missing_parts) {
    char* imappart = mime_imap_part_address(part);
    if (imappart) imappartnum.Adopt(imappart);
  }

  /*
    AppleDouble part need special care: we need to output only the data
    fork part of it. The problem at this point is that we haven't yet
    decoded the children of the AppleDouble part therefore we will have
    to hope the datafork is the second one!
  */
  if (mime_typep(part, (MimeObjectClass*)&mimeMultipartAppleDoubleClass))
    partnum.AppendLiteral(".2");

  char* url;
  if (!imappartnum.IsEmpty()) {
    url = mime_set_url_imap_part(options->url, imappartnum.get(),
                                 partnum.get());
  } else {
    char* no_part_url = nullptr;
    if (options->part_to_load &&
        options->format_out == nsMimeOutput::nsMimeMessageBodyDisplay)
      no_part_url = mime_get_base_url(options->url);
    if (no_part_url) {
      url = mime_set_url_part(no_part_url, partnum.get(), false);
      PR_Free(no_part_url);
    } else {
      url = mime_set_url_part(options->url, partnum.get(), false);
    }
  }
  if (!url) return nullptr;

  char* name = MimeHeaders_get_name(part->headers, part->options);
  // let's stick the filename in the part so save as will work.
  if (!name) {
    // Mozilla platform code will correct the file extension
    // when copying the embedded image. That doesn't work
    // since our MailNews URLs don't allow setting the file
    // extension. So provide a filename and valid extension.
    char* ct =
        MimeHeaders_get(part->headers, HEADER_CONTENT_TYPE, false, false);
    if (ct) {
      name = ct;
      char* slash = strchr(name, '/');
      if (slash) *slash = '.';
      char* semi = strchr(name, ';');
      if (semi) *semi = 0;
    }
  }
  if (name) {
    char* withName = PR_smprintf("%s&filename=%s", url, name);
    PR_Free(url);
    PR_Free(name);
    if (!withName) return nullptr;
    url = withName;
  }

  char* temp = url;
  /* If there's a space in the url, escape the url.
     (This happens primarily on Windows and Unix.) */
  if (PL_strchr(url, ' ') || PL_strchr(url, '>') || PL_strchr(url, '%')) {
    temp = escape_for_mrel_subst(url);
    PR_Free(url);
  }
  return temp;
}

bool MimeCidMap::AddPart(MimeObject* part, const char* location) {
  if (!part) return false;

  if (!hash) {
    hash = PL_NewHashTable(20, PL_HashString, PL_CompareStrings,
                           PL_CompareValues, (PLHashAllocOps*)nullptr, nullptr);
    if (!hash) return false;
  }

  char* cid_key = ContentIdToCidKey(part);

  /* Choose the primary key: the absolute Content-Location URL when a location
     is given, otherwise the part's cid: URL. */
  char* absolute = nullptr;
  const char* key;
  if (location) {
    char* base_url =
        MimeHeaders_get(part->headers, HEADER_CONTENT_BASE, false, false);
    absolute = MakeAbsoluteURL(base_url ? base_url : this->base_url,
                               const_cast<char*>(location));
    PR_FREEIF(base_url);
    if (!absolute) {
      PR_FREEIF(cid_key);
      return false;
    }
    key = absolute;
  } else if (cid_key) {
    key = cid_key;
  } else {
    return false;
  }

  char* part_url = BuildPartUrl(part);
  if (!part_url) {
    PR_FREEIF(absolute);
    PR_FREEIF(cid_key);
    return false;
  }

  PL_HashTableAdd(hash, key, new MimeCidValue(part, part_url));

  /* rhp - If this part ALSO has a Content-ID we need to put that into
           the hash table and this is what this code does.
     The primary key already owns the cid: URL when no location was supplied,
     so only add the extra mapping for a Content-Location style key. */
  if (location && cid_key) {
    if (Lookup(cid_key))
      PR_FREEIF(cid_key);
    else
      PL_HashTableAdd(hash, cid_key, new MimeCidValue(part, part_url));
  }

  PR_Free(part_url);
  return true;
}

static int push_tag(MimeCidMap* self, const char* buf, int32_t size) {
  if (size < 0) return MIME_OUT_OF_MEMORY;

  /* curtag_length and curtag_max are int32_t. Refuse arithmetic that would
     overflow them, rather than skip the growth and let the memcpy overrun. */
  mozilla::CheckedInt<int32_t> needed =
      mozilla::CheckedInt<int32_t>(self->curtag_length) + size;
  if (!needed.isValid()) return MIME_OUT_OF_MEMORY;

  if (needed.value() > self->curtag_max) {
    mozilla::CheckedInt<int32_t> new_max =
        mozilla::CheckedInt<int32_t>(self->curtag_max) +
        mozilla::CheckedInt<int32_t>(size) * 2;
    if (!new_max.isValid()) return MIME_OUT_OF_MEMORY;
    if (new_max.value() < 1024) new_max = 1024;

    char* newBuf = (char*)PR_Realloc(self->curtag, new_max.value());
    NS_ENSURE_TRUE(newBuf, MIME_OUT_OF_MEMORY);
    self->curtag = newBuf;
    self->curtag_max = new_max.value();
  }
  memcpy(self->curtag + self->curtag_length, buf, size);
  self->curtag_length += size;
  return 0;
}

// Whether the tag currently in curtag is an <img ...> start tag.
static bool tag_is_image(const MimeCidMap* self) {
  const char* tag = self->curtag;
  if (!tag || tag[0] != '<') return false;
  if ((tag[1] != 'i' && tag[1] != 'I') || (tag[2] != 'm' && tag[2] != 'M') ||
      (tag[3] != 'g' && tag[3] != 'G')) {
    return false;
  }
  char next = tag[4];
  return next == '\0' || next == '>' || next == '/' || next == '\t' ||
         next == '\n' || next == '\f' || next == '\r' || next == ' ';
}

// The end tags of elements whose content isn't parsed as markup. Not
// <noscript>, since scripting is disabled in messages.
static const char* const kRawTextEnds[] = {
    "</iframe", "</noembed",  "</noframes", "</plaintext", "</script",
    "</style",  "</textarea", "</title",    "</xmp"};
static const char kCommentEnd[] = "-->";

// Whether c is whitespace for the HTML tokenizer.
static bool is_html_whitespace(char c) {
  return c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ';
}

// If the tag starts the content of an element which isn't parsed as markup,
// returns the end tag that ends it, otherwise null.
static const char* raw_text_end_for_tag(const char* tag, int32_t length) {
  int32_t nameEnd = 1;
  while (nameEnd < length && mozilla::IsAsciiAlphanumeric(tag[nameEnd])) {
    nameEnd++;
  }
  if (nameEnd == 1 || nameEnd == length ||
      !(is_html_whitespace(tag[nameEnd]) || tag[nameEnd] == '/' ||
        tag[nameEnd] == '>')) {
    return nullptr;
  }
  nsDependentCSubstring name(tag + 1, nameEnd - 1);
  for (const char* end : kRawTextEnds) {
    if (name.LowerCaseEqualsASCII(end + 2)) {
      return end;
    }
  }
  return nullptr;
}

// Whether a comment starting with the given tag also ends with it.
static bool comment_ends_in_tag(const char* tag, int32_t length) {
  // The text between "<!--" and ">".
  const char* text = tag + 4;
  int32_t textLength = length - 5;
  if (textLength == 0 || (textLength == 1 && text[0] == '-')) {
    return true;
  }
  return textLength >= 2 && text[textLength - 2] == '-' &&
         text[textLength - 1] == '-';
}

// Returns the length of the longest start of end that the first matched
// characters of end followed by c end with, ignoring ASCII case.
static int32_t extend_raw_text_end_match(const char* end, int32_t matched,
                                         char c) {
  if (mozilla::IsAsciiUppercaseAlpha(c)) {
    c += 'a' - 'A';
  }
  int32_t endLength = strlen(end);
  for (int32_t k = std::min(matched + 1, endLength); k > 0; k--) {
    if (end[k - 1] == c && !memcmp(end, end + matched - (k - 1), k - 1)) {
      return k;
    }
  }
  return 0;
}

// Returns how much of buf comes before the end of the current comment or
// element content, and resets self->rawtext_end if the end is in buf.
static int32_t scan_raw_text(MimeCidMap* self, const char* buf, int32_t size) {
  const char* end = self->rawtext_end;
  const int32_t endLength = strlen(end);
  const bool isComment = end == kCommentEnd;
  int32_t& matched = self->rawtext_end_matched;
  for (int32_t i = 0; i < size; i++) {
    char c = buf[i];
    // An end tag needs the name to be followed by one of these.
    if (!isComment && matched == endLength &&
        (is_html_whitespace(c) || c == '/' || c == '>')) {
      self->rawtext_end = nullptr;
      matched = 0;
      return i;
    }
    matched = extend_raw_text_end_match(end, matched, c);
    if (isComment && matched == endLength) {
      self->rawtext_end = nullptr;
      matched = 0;
      return i + 1;
    }
  }
  return size;
}

// Where Process sends its output (or collected cid: keys).
struct CidSink {
  MimeCidMode mode;
  MimeConverterOutputCallback write_fn;
  MimeClosure closure;
  nsTArray<nsCString>* collected;

  bool Collecting() const { return mode == MimeCidMode::Collect; }

  int Write(const char* buf, int32_t size) const {
    if (mode == MimeCidMode::Collect || !write_fn) return 0;
    return write_fn(buf, size, closure);
  }

  void Collect(const char* buf, int32_t size) const {
    if (collected) collected->AppendElement(nsCString(buf, size));
  }
};

static int flush_tag(MimeCidMap* self, const CidSink& out) {
  int length = self->curtag_length;
  char* buf;
  int status;

  if (self->curtag == nullptr || length == 0) return 0;

  status = push_tag(self, "", 1); /* Push on a trailing NULL. */
  if (status < 0) return status;
  buf = self->curtag;
  PR_ASSERT(*buf == '<' && buf[length - 1] == '>');
  bool allowTag = !self->img_only || tag_is_image(self);
  while (*buf) {
    char c;
    char* absolute;
    char* part_url;
    char* ptr = buf;
    char* ptr2;
    char quoteDelimiter = '\0';
    while (*ptr && *ptr != '=') ptr++;
    if (*ptr == '=') {
      /* Ignore = and leading space. */
      /* Safe, because there's a '>' at the end! */
      do {
        ptr++;
      } while (IS_SPACE(*ptr));
      if (*ptr == '"' || *ptr == '\'') {
        quoteDelimiter = *ptr;
        /* Take up the quote and leading space here as well. */
        /* Safe because there's a '>' at the end */
        do {
          ptr++;
        } while (IS_SPACE(*ptr));
      }
    }
    status = out.Write(buf, ptr - buf);
    if (status < 0) return status;
    buf = ptr;
    if (!*buf) break;
    if (quoteDelimiter) {
      ptr = PL_strnchr(buf, quoteDelimiter, length - (buf - self->curtag));
    } else {
      for (ptr = buf; *ptr; ptr++) {
        if (*ptr == '>' || IS_SPACE(*ptr)) break;
      }
      PR_ASSERT(*ptr);
    }
    if (!ptr || !*ptr) break;

    if (buf < ptr) {
      // If the whole value is a cid: URL, or the URL of a related part,
      // substitute the mailbox part URL. Not a word within the value: it may
      // e.g. be in the query of a URL to elsewhere, which would then get the
      // part URL.
      ptr2 = ptr;
      while ((ptr2 > buf) && IS_SPACE(ptr2[-1])) ptr2--;
      /* Compare the beginning of the word with "cid:". Yuck. */
      if (((ptr2 - buf) > 4) &&
          ((buf[0] == 'c' || buf[0] == 'C') &&
           (buf[1] == 'i' || buf[1] == 'I') &&
           (buf[2] == 'd' || buf[2] == 'D') && buf[3] == ':')) {
        // Make sure it's lowercase, otherwise it won't be found in the hash
        // table
        buf[0] = 'c';
        buf[1] = 'i';
        buf[2] = 'd';

        /* Null terminate the word so we can... */
        c = *ptr2;
        *ptr2 = '\0';

        if (out.Collecting()) {
          if (allowTag) out.Collect(buf, ptr2 - buf);
        } else if (allowTag) {
          /* Construct a URL out of the word. */
          absolute = MakeAbsoluteURL(self->base_url, buf);

          /* See if we have a mailbox part URL
             corresponding to this cid. */
          part_url = nullptr;
          MimeCidValue* value = nullptr;
          if (absolute) {
            value = self->Lookup(buf);
            part_url = value ? value->m_url : nullptr;
            PR_FREEIF(absolute);
          }

          /*If we found a mailbox part URL, write that out instead.*/
          if (part_url && self->AcceptPart(value->m_obj)) {
            status = out.Write(part_url, strlen(part_url));
            if (status < 0) return status;
            buf = ptr2; /* skip over the cid: URL we substituted */

            if (!self->is_part_in_hidden_alternative && value->m_obj)
              value->m_obj->dontShowAsAttachment = true;
          }
        }

        /* Restore the character that we nulled. */
        *ptr2 = c;
      }
      /* rhp - if we get here, we should still check against the hash table! */
      else if (!out.Collecting()) {
        char holder = *ptr2;
        char* realout;

        *ptr2 = '\0';

        /* Construct a URL out of the word. */
        absolute = MakeAbsoluteURL(self->base_url, buf);

        /* See if we have a mailbox part URL
           corresponding to this cid. */
        MimeCidValue* value;
        if (absolute)
          value = self->Lookup(absolute);
        else
          value = self->Lookup(buf);
        realout = value ? value->m_url : nullptr;

        *ptr2 = holder;
        PR_FREEIF(absolute);

        if (realout && allowTag && self->AcceptPart(value->m_obj)) {
          status = out.Write(realout, strlen(realout));
          if (status < 0) return status;
          buf = ptr2; /* skip over the cid: URL we substituted */

          if (!self->is_part_in_hidden_alternative && value->m_obj)
            value->m_obj->dontShowAsAttachment = true;
        }
      }
      /* rhp - if we get here, we should still check against the hash table! */

      // Include the trailing whitespace of the value.
      while ((ptr2 < ptr) && (IS_SPACE(*ptr2))) ptr2++;

      /* Write whatever original text remains after
         cid: URL substitution. */
      status = out.Write(buf, ptr2 - buf);
      if (status < 0) return status;
      buf = ptr2;
    }
  }
  if (buf && *buf) {
    status = out.Write(buf, strlen(buf));
    if (status < 0) return status;
  }
  self->curtag_length = 0;
  return 0;
}

int MimeCidMap::Process(const char* buf, int32_t size, MimeCidMode mode,
                        MimeConverterOutputCallback write_fn,
                        MimeClosure closure,
                        nsTArray<nsCString>* collected) {
  CidSink out{mode, write_fn, closure, collected};
  char* ptr;
  int32_t delta;
  int status;
  while (size > 0) {
    // Comments and the content of elements like <style> may look like tags,
    // but aren't, so don't substitute anything in them.
    if (rawtext_end) {
      delta = scan_raw_text(this, buf, size);
      status = out.Write(buf, delta);
      if (status < 0) return status;
      buf += delta;
      size -= delta;
      continue;
    }
    if (curtag_length > 0) {
      ptr = PL_strnchr(buf, '>', size);
      if (!ptr) {
        return push_tag(this, buf, size);
      }
      delta = ptr - buf + 1;
      status = push_tag(this, buf, delta);
      if (status < 0) return status;
      if (curtag_length >= 5 && !strncmp(curtag, "<!--", 4)) {
        status = out.Write(curtag, curtag_length);
        if (status < 0) return status;
        if (!comment_ends_in_tag(curtag, curtag_length)) {
          rawtext_end = kCommentEnd;
          rawtext_end_matched = 0;
        }
        curtag_length = 0;
      } else {
        const char* rawTextEnd = raw_text_end_for_tag(curtag, curtag_length);
        status = flush_tag(this, out);
        if (status < 0) return status;
        rawtext_end = rawTextEnd;
        rawtext_end_matched = 0;
      }
      buf += delta;
      size -= delta;
      continue;
    }
    ptr = PL_strnchr(buf, '<', size);
    if (ptr && ptr - buf >= size) ptr = 0;
    if (!ptr) {
      return out.Write(buf, size);
    }
    delta = ptr - buf;
    status = out.Write(buf, delta);
    if (status < 0) return status;
    buf += delta;
    size -= delta;
    PR_ASSERT(curtag_length == 0);
    status = push_tag(this, buf, 1);
    if (status < 0) return status;
    PR_ASSERT(curtag_length == 1);
    buf++;
    size--;
  }
  return 0;
}
