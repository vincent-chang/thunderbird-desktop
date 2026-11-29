/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Negative and boundary tests for multipart/mixed cid: handling.
 *
 * The positive behaviour (a referenced sibling image is rewritten to its
 * mailbox part URL) lives in test_cid_in_mixed.js. This file pins the cases
 * where the narrow multipart/mixed cid: support must stay out of the way:
 * no references, no match, attachments, non-images, nesting, forwarded
 * messages, alternate display modes, HTML edge cases, duplicate ids, srcset,
 * an encoded body, and a non-HTML first part.
 */

var {
  MessageGenerator,
  SyntheticMessageSet,
  SyntheticPartLeaf,
  SyntheticPartMultiMixed,
} = ChromeUtils.importESModule(
  "resource://testing-common/mailnews/MessageGenerator.sys.mjs"
);
var { MessageInjection } = ChromeUtils.importESModule(
  "resource://testing-common/mailnews/MessageInjection.sys.mjs"
);
var { PromiseTestUtils } = ChromeUtils.importESModule(
  "resource://testing-common/mailnews/PromiseTestUtils.sys.mjs"
);

var msgGen = new MessageGenerator();
var messageInjection = new MessageInjection({ mode: "local" });
var inbox = messageInjection.getInboxFolder();
var msgWindow = Cc["@mozilla.org/messenger/msgwindow;1"].createInstance(
  Ci.nsIMsgWindow
);

registerCleanupFunction(() => {
  Services.prefs.clearUserPref("mailnews.display.cid_in_mixed");
  Services.prefs.clearUserPref("mailnews.display.html_as");
  Services.prefs.clearUserPref("mailnews.display.disallow_mime_handlers");
  Services.prefs.clearUserPref("mail.inline_attachments");
  Services.prefs.clearUserPref("mail.inline_attachments.text");
});

add_setup(function () {
  Services.prefs.setBoolPref("mailnews.display.cid_in_mixed", true);
  // Render text attachments inline so their text shows up in the streamed
  // HTML, where part ordering and replacement can be observed.
  Services.prefs.setBoolPref("mail.inline_attachments", true);
  Services.prefs.setBoolPref("mail.inline_attachments.text", true);
});

function htmlPart(html) {
  return new SyntheticPartLeaf(html, { contentType: "text/html", format: "" });
}

function textPart(text, properties = {}) {
  return new SyntheticPartLeaf(text, {
    contentType: "text/plain",
    format: "",
    ...properties,
  });
}

function imagePart(contentId, filename, properties = {}) {
  return new SyntheticPartLeaf("PNGDATA", {
    contentType: "image/png",
    contentId,
    encoding: "base64",
    disposition: "inline",
    filename,
    format: "",
    ...properties,
  });
}

async function addMessage(bodyPart) {
  const synMsg = msgGen.makeMessage({ bodyPart });
  const synSet = new SyntheticMessageSet([synMsg]);
  await messageInjection.addSetsToFolders([inbox], [synSet]);
  return synSet.getMsgURI(0);
}

// Streams a message and resolves with the streamed text. `format` selects the
// stream converter type ("filter" renders the body as HTML, "attach" is the
// nsMimeMessageAttach path). `wrapped` is forwarded to PromiseStreamListener.
async function streamMessage(msgURI, { format = "filter", wrapped } = {}) {
  const msgService = MailServices.messageServiceFromURI(msgURI);
  const streamListener = new PromiseTestUtils.PromiseStreamListener(wrapped);
  msgService.streamMessage(
    msgURI,
    streamListener,
    msgWindow,
    null,
    true,
    format,
    false
  );
  return streamListener.promise;
}

// Streams in the default HTML mode and captures the attachment list.
async function streamWithAttachments(msgURI) {
  let attachments;
  const data = await streamMessage(msgURI, {
    wrapped: {
      onStopRequest(request) {
        request.QueryInterface(Ci.nsIMailChannel);
        attachments = request.attachments;
      },
    },
  });
  return { data, attachments };
}

// 1. No cid: reference at all. A Content-ID on a sibling image does not turn
// on replacement, so the image keeps its ordinary multipart/mixed output.
add_task(async function test_no_cid_reference() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart("<p>BODY_MARKER</p>"),
    imagePart("unreferenced@test", "unreferenced.png"),
  ]);
  const { data, attachments } = await streamWithAttachments(
    await addMessage(mixed)
  );

  Assert.ok(data.includes("BODY_MARKER"), "body must still be rendered");
  Assert.ok(
    !data.includes("cid:unreferenced@test"),
    "an unreferenced Content-ID must not appear in the body"
  );
  Assert.ok(
    data.includes("part="),
    "the unreferenced image must still be output as a sibling part"
  );
  Assert.equal(
    attachments.length,
    1,
    "the image must stay the only attachment"
  );
  Assert.ok(
    String(attachments[0].getProperty("displayName")).includes("unreferenced"),
    "the unreferenced image must still be listed"
  );
  Assert.ok(
    String(attachments[0].getProperty("url")).includes("part="),
    "the unreferenced image must keep its mailbox part URL"
  );
});

// 2. A cid: reference with no matching part is left untouched, and nothing
// else about the message changes.
add_task(async function test_cid_without_match() {
  const baselineMixed = new SyntheticPartMultiMixed([
    htmlPart("<p>BODY_MARKER</p>"),
    textPart("TAIL_MARKER", { filename: "a.txt", disposition: "inline" }),
  ]);
  const baseline = await streamWithAttachments(
    await addMessage(baselineMixed)
  );
  Assert.equal(
    baseline.attachments.length,
    1,
    "the baseline must list the named text attachment"
  );

  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:missing@test">'),
    textPart("TAIL_MARKER", { filename: "a.txt", disposition: "inline" }),
  ]);
  const { data, attachments } = await streamWithAttachments(
    await addMessage(mixed)
  );

  Assert.ok(
    data.includes('src="cid:missing@test"'),
    "an unmatched cid: reference must be preserved"
  );
  Assert.ok(data.includes("TAIL_MARKER"), "the following part must be output");
  Assert.equal(
    attachments.length,
    baseline.attachments.length,
    "the attachment count must match one without the cid reference"
  );
  Assert.ok(
    attachments.length > 0,
    "the message must still list an attachment"
  );
  Assert.ok(
    String(attachments[0].getProperty("displayName")).includes("a.txt"),
    "the attachment must be unchanged"
  );
});

// 3. An image with Content-Disposition: attachment is not a cid: target even
// when the body references it. It must not be substituted and must stay in
// the attachment list.
add_task(async function test_attachment_disposition_is_not_replaced() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:att1@test">'),
    // A filename alone makes the generator emit
    // "Content-Disposition: attachment; filename=...".
    new SyntheticPartLeaf("PNGDATA", {
      contentType: "image/png",
      contentId: "att1@test",
      encoding: "base64",
      filename: "att1.png",
      format: "",
    }),
  ]);
  const { data, attachments } = await streamWithAttachments(
    await addMessage(mixed)
  );

  Assert.ok(
    data.includes('src="cid:att1@test"'),
    "an attachment-dispositioned image must not be substituted"
  );
  Assert.equal(
    attachments.length,
    1,
    "the image must stay in the attachment list"
  );
  Assert.ok(
    String(attachments[0].getProperty("displayName")).includes("att1.png"),
    "the attachment-dispositioned image must be listed"
  );
});

// 4. A referenced part that is not an image is not substituted.
add_task(async function test_non_image_cid_is_not_replaced() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:txt@test">'),
    textPart("TEXT_PART_BODY", { contentId: "txt@test" }),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(
    data.includes('src="cid:txt@test"'),
    "a non-image cid: reference must not be substituted"
  );
  Assert.ok(
    data.includes("TEXT_PART_BODY"),
    "the referenced text part must still be output"
  );
});

// 5. The outer multipart/mixed cannot resolve a cid: that lives inside a
// nested multipart/mixed; the nested one resolves its own references.
add_task(async function test_nested_mixed_is_not_resolved_by_outer() {
  const innerMixed = new SyntheticPartMultiMixed([
    htmlPart('<p>INNER_BODY</p><img src="cid:innerimg@test">'),
    imagePart("innerimg@test", "inner.png"),
  ]);
  const outerMixed = new SyntheticPartMultiMixed([
    htmlPart('<p>OUTER_BODY</p><img src="cid:innerimg@test">'),
    innerMixed,
  ]);
  const data = await streamMessage(await addMessage(outerMixed));

  Assert.ok(data.includes("OUTER_BODY"), "outer body must be rendered");
  Assert.ok(data.includes("INNER_BODY"), "inner body must be rendered");
  Assert.ok(
    data.includes('src="cid:innerimg@test"'),
    "the outer reference must be preserved"
  );
  Assert.equal(
    (data.match(/cid:innerimg@test/g) || []).length,
    1,
    "only the outer reference may remain; the inner one must be replaced"
  );
  Assert.ok(
    /src="[^"]*part=[\d.]+"/.test(data),
    "the nested reference must become a mailbox part URL"
  );
});

// 6. The outer multipart/mixed cannot resolve a cid: that belongs to a
// forwarded message/rfc822; the forwarded message's own multipart/mixed can.
add_task(async function test_forwarded_rfc822_is_not_resolved_by_outer() {
  const forwardedBody = new SyntheticPartMultiMixed([
    htmlPart('<p>FWD_INNER</p><img src="cid:fwdimg@test">'),
    imagePart("fwdimg@test", "fwd.png"),
  ]);
  const forwardedMessage = msgGen.makeMessage({ bodyPart: forwardedBody });
  const forwardedPart = new SyntheticPartLeaf(
    forwardedMessage.toMessageString(),
    { contentType: "message/rfc822", format: "" }
  );
  const outerMixed = new SyntheticPartMultiMixed([
    htmlPart('<p>OUTER_BODY</p><img src="cid:fwdimg@test">'),
    forwardedPart,
  ]);
  const data = await streamMessage(await addMessage(outerMixed));

  Assert.ok(data.includes("OUTER_BODY"), "outer body must be rendered");
  Assert.ok(data.includes("FWD_INNER"), "forwarded body must be rendered");
  Assert.equal(
    (data.match(/cid:fwdimg@test/g) || []).length,
    1,
    "only the outer reference may remain; the forwarded one must be replaced"
  );
  Assert.ok(
    /src="[^"]*part=[\d.]+"/.test(data),
    "the forwarded message's own reference must become a part URL"
  );
});

// 7. The first non-attachment text/html part is the head; a later text/html
// part is output normally and is not mistaken for the head.
add_task(async function test_multiple_html_parts() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>FIRST_HTML</p><img src="cid:img1@test">'),
    imagePart("img1@test", "img1.png"),
    htmlPart("<p>SECOND_HTML</p>"),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(data.includes("FIRST_HTML"), "the first HTML part is the head");
  Assert.ok(data.includes("SECOND_HTML"), "the second HTML part is output");
  Assert.ok(
    !data.includes('src="cid:img1@test"'),
    "the head's reference must be replaced"
  );
  Assert.ok(/src="[^"]*part=[\d.]+"/.test(data), "must use a mailbox part URL");
});

// 8. html_as=4 parses multipart/mixed in basic mode, so cid: is left alone
// and every part is shown. The "filter" stream type never reads html_as, so
// this goes through the body-display converter, as the message pane does.
add_task(async function test_html_as_4_disables_cid_mode() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:img1@test">'),
    imagePart("img1@test", "img1.png"),
    textPart("TAIL_MARKER"),
  ]);
  const msgURI = await addMessage(mixed);

  const baseline = await apply_mime_conversion(msgURI, null).promise;
  Assert.ok(
    !baseline.includes('src="cid:img1@test"'),
    "html_as=0 must activate cid substitution"
  );

  Services.prefs.setIntPref("mailnews.display.html_as", 4);
  let data;
  try {
    data = await apply_mime_conversion(msgURI, null).promise;
  } finally {
    Services.prefs.clearUserPref("mailnews.display.html_as");
  }

  Assert.ok(
    data.includes('src="cid:img1@test"'),
    "html_as=4 must not substitute cid:"
  );
  Assert.ok(data.includes("BODY_MARKER"), "the HTML part must be shown");
  Assert.ok(data.includes("TAIL_MARKER"), "all parts must be shown");
});

// 9. The nsMimeMessageAttach stream format disables the buffered cid path.
add_task(async function test_attach_format_disables_cid_mode() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:img1@test">'),
    imagePart("img1@test", "img1.png"),
  ]);
  const data = await streamMessage(await addMessage(mixed), {
    format: "attach",
  });

  Assert.ok(
    data.includes('src="cid:img1@test"'),
    "the attach format must not substitute cid:"
  );
  Assert.ok(data.includes("BODY_MARKER"), "the body must still be rendered");
});

// 10. mail.inline_attachments=false disables the cid path.
add_task(async function test_inline_attachments_off_disables_cid_mode() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:img1@test">'),
    imagePart("img1@test", "img1.png"),
  ]);
  const msgURI = await addMessage(mixed);

  Services.prefs.setBoolPref("mail.inline_attachments", false);
  let data;
  try {
    data = await streamMessage(msgURI);
  } finally {
    Services.prefs.setBoolPref("mail.inline_attachments", true);
  }

  Assert.ok(
    data.includes('src="cid:img1@test"'),
    "inline attachments off must not substitute cid:"
  );
  Assert.ok(data.includes("BODY_MARKER"), "the body must still be rendered");
});

// 11. Comments, script and style content are not markup, so their cid: text
// is not collected or replaced; a real <img> reference is.
add_task(async function test_cid_in_comment_script_style() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart(
      "<!-- cid:img1@test -->" +
        '<script>var x="cid:img1@test"</script>' +
        "<style>a{background:url(cid:img1@test)}</style>" +
        '<img src="cid:img1@test">'
    ),
    imagePart("img1@test", "img1.png"),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(
    data.includes("<!-- cid:img1@test -->"),
    "the comment must be preserved"
  );
  Assert.ok(
    data.includes('var x="cid:img1@test"'),
    "the script content must be preserved"
  );
  Assert.ok(
    data.includes("a{background:url(cid:img1@test)}"),
    "the style content must be preserved"
  );
  Assert.ok(
    !data.includes('src="cid:img1@test"'),
    "the real image reference must be replaced"
  );
  Assert.ok(/src="[^"]*part=[\d.]+"/.test(data), "must use a mailbox part URL");
});

// 12. Tag and attribute names are case-insensitive and both quote styles are
// accepted.
add_task(async function test_uppercase_single_quotes() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart("<p>BODY_MARKER</p><IMG SRC='CID:img1@test'>"),
    imagePart("img1@test", "img1.png"),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(
    !data.includes("CID:img1@test"),
    "the uppercase cid: value must be replaced"
  );
  Assert.ok(
    /src='[^']*part=[\d.]+'/i.test(data),
    "the value must be replaced inside single quotes"
  );
});

// 13. <a href="cid:..."> is not replaced (only <img> is); an <img> is.
add_task(async function test_anchor_is_not_replaced() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart(
      '<p>BODY_MARKER</p><a href="cid:img1@test">LINK</a>' +
        '<img src="cid:img1@test">'
    ),
    imagePart("img1@test", "img1.png"),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(
    data.includes('href="cid:img1@test"'),
    "the anchor reference must be preserved"
  );
  Assert.ok(
    !data.includes('src="cid:img1@test"'),
    "the image reference must be replaced"
  );
  Assert.ok(data.includes("LINK"), "the anchor text must be preserved");
});

// 14. Duplicate Content-IDs are first-wins: the first part is substituted,
// the later duplicate is output normally and both stay attachments.
add_task(async function test_duplicate_content_id_first_wins() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:dup@test">'),
    imagePart("dup@test", "dup1.png"),
    imagePart("dup@test", "dup2.png"),
  ]);
  const { data, attachments } = await streamWithAttachments(
    await addMessage(mixed)
  );

  Assert.ok(
    !data.includes('src="cid:dup@test"'),
    "the first occurrence of a duplicate cid must be replaced"
  );
  Assert.ok(
    data.includes("dup1.png"),
    "the reference must resolve to the first part's URL"
  );
  Assert.equal(
    attachments.length,
    2,
    "both duplicate parts must stay in the attachment list"
  );
  const names = attachments.map(a => String(a.getProperty("displayName")));
  Assert.ok(
    names.some(name => name.includes("dup1.png")),
    "the first duplicate must be listed"
  );
  Assert.ok(
    names.some(name => name.includes("dup2.png")),
    "the later duplicate must be output and listed"
  );
});

// 15. srcset follows the same "whole value is a cid: URL" rule as any other
// <img> attribute: a bare cid: value is replaced, a value with a descriptor is
// left alone, and neither crashes.
add_task(async function test_srcset() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart(
      '<p>BODY_MARKER</p>' +
        '<img src="cid:img1@test" srcset="cid:img1@test 1x">' +
        '<img srcset="cid:img1@test">'
    ),
    imagePart("img1@test", "img1.png"),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(
    !data.includes('src="cid:img1@test"'),
    "the src attribute must be replaced"
  );
  Assert.ok(
    data.includes('srcset="cid:img1@test 1x"'),
    "a srcset value with a descriptor is not a bare cid: URL"
  );
  Assert.ok(
    !data.includes('srcset="cid:img1@test"'),
    "a bare cid: srcset value must be replaced"
  );
  Assert.ok(
    /srcset="[^"]*part=[\d.]+"/.test(data),
    "the bare srcset must become a mailbox part URL"
  );
});

// 16. A base64-encoded HTML head is decoded for scanning, so its cid:
// reference is still collected and replaced.
add_task(async function test_base64_head() {
  const html =
    '<p>BEFORE</p><img src="cid:img1@test"><p>AFTER</p>';
  const mixed = new SyntheticPartMultiMixed([
    new SyntheticPartLeaf(btoa(html), {
      contentType: "text/html",
      encoding: "base64",
      format: "",
    }),
    imagePart("img1@test", "img1.png"),
  ]);
  const data = await streamMessage(await addMessage(mixed));

  Assert.ok(
    !data.includes('src="cid:img1@test"'),
    "the decoded cid: reference must be replaced"
  );
  Assert.ok(
    data.includes("BEFORE") && data.includes("AFTER"),
    "the decoded surrounding HTML must be preserved"
  );
  Assert.ok(/src="[^"]*part=[\d.]+"/.test(data), "must use a mailbox part URL");
});

// 17. When the first child is not text/html, cid mode is not activated; the
// message keeps its ordinary multipart/mixed output.
add_task(async function test_first_child_not_html() {
  const mixed = new SyntheticPartMultiMixed([
    textPart("FIRST_TEXT_BODY"),
    htmlPart('<p>SECOND_HTML</p><img src="cid:img1@test">'),
    imagePart("img1@test", "img1.png"),
  ]);
  const { data, attachments } = await streamWithAttachments(
    await addMessage(mixed)
  );

  Assert.ok(
    data.includes("FIRST_TEXT_BODY"),
    "the plain text first part must be output"
  );
  Assert.ok(data.includes("SECOND_HTML"), "the later HTML part must be output");
  Assert.ok(
    data.includes('src="cid:img1@test"'),
    "the later HTML reference must be preserved without a cid head"
  );
  Assert.equal(attachments.length, 1, "the image must be a normal attachment");
  Assert.ok(
    String(attachments[0].getProperty("displayName")).includes("img1.png"),
    "the image must be listed"
  );
});

// 18. The paranoid "disallow all mime handlers" whitelist (100) does not list
// the multipart/mixed cid: subclass, so the feature must stay off for such
// messages instead of the class being demoted to mimeExternalObject.
// html_as=3 is required to reach the guard: at html_as=4 basic formatting
// already skips it, and at html_as=0 the sanitizer pref fixup forces 1. The
// sanitizer keeps cid: embeds, so the preserved reference stays visible.
add_task(async function test_disallow_mime_handlers_100_keeps_old_class() {
  const mixed = new SyntheticPartMultiMixed([
    htmlPart('<p>BODY_MARKER</p><img src="cid:img1@test">'),
    imagePart("img1@test", "img1.png"),
  ]);
  const msgURI = await addMessage(mixed);

  Services.prefs.setIntPref("mailnews.display.html_as", 3);
  Services.prefs.setIntPref("mailnews.display.disallow_mime_handlers", 100);
  let data;
  try {
    data = await apply_mime_conversion(msgURI, null).promise;
  } finally {
    Services.prefs.clearUserPref("mailnews.display.html_as");
    Services.prefs.clearUserPref("mailnews.display.disallow_mime_handlers");
  }

  Assert.ok(
    data.includes('src="cid:img1@test"'),
    "the 100 whitelist must keep the old class, leaving cid: unsubstituted"
  );
  Assert.ok(data.includes("BODY_MARKER"), "the body must still be rendered");
});
