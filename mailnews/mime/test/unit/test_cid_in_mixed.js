/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Tests for multipart/mixed cid: handling.
 *
 * A cid: URL in the HTML body of a multipart/mixed message is rewritten to the
 * mailbox part URL of the referenced sibling, which is then rendered once, in
 * place, instead of as a separate part. Unlike multipart/related, the
 * referenced part stays listed as an attachment.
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
var inbox;
var msgWindow = Cc["@mozilla.org/messenger/msgwindow;1"].createInstance(
  Ci.nsIMsgWindow
);

registerCleanupFunction(() => {
  Services.prefs.clearUserPref("mailnews.display.cid_in_mixed");
  Services.prefs.clearUserPref("mail.inline_attachments");
  Services.prefs.clearUserPref("mail.inline_attachments.text");
});

add_setup(function () {
  inbox = messageInjection.getInboxFolder();
  Services.prefs.setBoolPref("mailnews.display.cid_in_mixed", true);
  // Render text attachments inline so their content is visible in the
  // streamed HTML and its position relative to the body can be checked.
  Services.prefs.setBoolPref("mail.inline_attachments", true);
  Services.prefs.setBoolPref("mail.inline_attachments.text", true);
});

async function streamMessage(msgURI, wrapped) {
  const msgService = MailServices.messageServiceFromURI(msgURI);
  const streamListener = new PromiseTestUtils.PromiseStreamListener(wrapped);
  msgService.streamMessage(
    msgURI,
    streamListener,
    msgWindow,
    null,
    true,
    "filter",
    false
  );
  return streamListener.promise;
}

add_task(async function test_pref_exists_and_head_precedes_attachment() {
  Assert.equal(
    Services.prefs.getBoolPref("mailnews.display.cid_in_mixed"),
    true,
    "pref must exist"
  );

  const html = new SyntheticPartLeaf("<p>BODY_MARKER</p>", {
    contentType: "text/html",
    format: "",
  });
  const attach = new SyntheticPartLeaf("ATTACH_MARKER", {
    contentType: "text/plain",
    filename: "a.txt",
    disposition: "attachment",
    format: "",
  });
  const mixed = new SyntheticPartMultiMixed([html, attach]);

  const synMsg = msgGen.makeMessage({ bodyPart: mixed });
  const synSet = new SyntheticMessageSet([synMsg]);
  await messageInjection.addSetsToFolders([inbox], [synSet]);

  const data = await streamMessage(synSet.getMsgURI(0));
  Assert.ok(data.includes("BODY_MARKER"));
  Assert.ok(data.includes("ATTACH_MARKER"));
  Assert.ok(
    data.indexOf("BODY_MARKER") < data.indexOf("ATTACH_MARKER"),
    "body must be output before the attachment"
  );
});

add_task(async function test_cid_image_is_inline_and_stays_attachment() {
  const html = new SyntheticPartLeaf(
    '<p>BEFORE</p><img src="cid:img1@test"><p>AFTER</p>',
    { contentType: "text/html", format: "" }
  );
  // Named and inline: libmime drops unnamed parts that can be displayed inline
  // from the attachment list, which would hide the behaviour under test. The
  // name comes from the Content-Type "name" parameter (not Content-Disposition,
  // which is a bare "inline"), and MimeHeaders_get_name still finds it.
  const image = new SyntheticPartLeaf("PNGDATA", {
    contentType: "image/png",
    contentId: "img1@test",
    encoding: "base64",
    disposition: "inline",
    filename: "img1.png",
    format: "",
  });
  const attach = new SyntheticPartLeaf("ATTACH", {
    contentType: "text/plain",
    filename: "a.txt",
    disposition: "attachment",
    format: "",
  });
  const mixed = new SyntheticPartMultiMixed([html, image, attach]);

  const synMsg = msgGen.makeMessage({ bodyPart: mixed });
  const synSet = new SyntheticMessageSet([synMsg]);
  await messageInjection.addSetsToFolders([inbox], [synSet]);

  let attachments;
  const data = await streamMessage(synSet.getMsgURI(0), {
    onStopRequest(request) {
      request.QueryInterface(Ci.nsIMailChannel);
      attachments = request.attachments;
    },
  });

  Assert.ok(!data.includes('src="cid:img1@test"'), "cid: must be replaced");
  Assert.ok(/src="[^"]*part=[\d.]+/.test(data), "must use a mailbox part URL");
  Assert.equal(
    (data.match(/<img/g) || []).length,
    1,
    "referenced image must be rendered once, at the reference position"
  );
  Assert.ok(data.indexOf("BEFORE") < data.indexOf("<img"));
  Assert.ok(data.indexOf("<img") < data.indexOf("AFTER"));

  Assert.equal(
    attachments.length,
    2,
    "the cid image and the text attachment must both be listed"
  );
  const imageAttachment = attachments.find(a =>
    String(a.getProperty("displayName")).includes("img1")
  );
  Assert.ok(imageAttachment, "the cid image must stay in the attachment list");
  Assert.ok(
    String(imageAttachment.getProperty("url")).includes("part="),
    "the cid image must keep a mailbox part URL"
  );
});

// Turning the pref off must roll back to the plain multipart/mixed output: the
// cid: reference is left untouched instead of being rewritten to a part URL.
add_task(async function test_pref_off_preserves_cid() {
  Services.prefs.setBoolPref("mailnews.display.cid_in_mixed", false);
  try {
    const html = new SyntheticPartLeaf(
      '<p>BODY_MARKER</p><img src="cid:img1@test">',
      { contentType: "text/html", format: "" }
    );
    const image = new SyntheticPartLeaf("PNGDATA", {
      contentType: "image/png",
      contentId: "img1@test",
      encoding: "base64",
      disposition: "inline",
      filename: "img1.png",
      format: "",
    });
    const mixed = new SyntheticPartMultiMixed([html, image]);

    const synMsg = msgGen.makeMessage({ bodyPart: mixed });
    const synSet = new SyntheticMessageSet([synMsg]);
    await messageInjection.addSetsToFolders([inbox], [synSet]);

    const data = await streamMessage(synSet.getMsgURI(0));
    Assert.ok(
      data.includes('src="cid:img1@test"'),
      "pref off must leave the cid: reference unchanged"
    );
  } finally {
    Services.prefs.setBoolPref("mailnews.display.cid_in_mixed", true);
  }
});
