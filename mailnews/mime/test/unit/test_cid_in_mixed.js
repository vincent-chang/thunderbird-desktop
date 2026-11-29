/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Characterization tests for multipart/mixed cid: handling.
 *
 * cid: substitution inside multipart/mixed is not implemented yet. These
 * tests pin the state before it is: the pref exists and can be set, and the
 * HTML body is still output before a following attachment.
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

async function streamMessage(msgURI) {
  const msgService = MailServices.messageServiceFromURI(msgURI);
  const streamListener = new PromiseTestUtils.PromiseStreamListener();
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
