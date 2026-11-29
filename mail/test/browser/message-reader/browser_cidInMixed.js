/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Tests that a cid: URL in the HTML body of a multipart/mixed message is
 * resolved to a sibling image part and rendered at the reference position,
 * while the image and the other attachments stay in the attachment pane.
 */

"use strict";

var { get_about_message, open_message_from_file } = ChromeUtils.importESModule(
  "resource://testing-common/mail/FolderDisplayHelpers.sys.mjs"
);

add_setup(async function () {
  Services.prefs.setBoolPref("mailnews.display.cid_in_mixed", true);
  // cid: substitution is only active when inline attachments are shown.
  Services.prefs.setBoolPref("mail.inline_attachments", true);
  // Keep text attachments out of the body, so the only <img> in the document
  // is the one the body references.
  Services.prefs.setBoolPref("mail.inline_attachments.text", false);

  registerCleanupFunction(() => {
    Services.prefs.clearUserPref("mailnews.display.cid_in_mixed");
    Services.prefs.clearUserPref("mail.inline_attachments");
    Services.prefs.clearUserPref("mail.inline_attachments.text");
  });
});

add_task(async function test_cid_image_in_multipart_mixed() {
  const stopListening = TestUtils.listenForConsoleMessages();

  let msgc;
  let consoleMessages;
  let bodyInnerID;
  let aboutInnerID;
  try {
    const file = new FileUtils.File(getTestFilePath("data/cid-in-mixed.eml"));
    msgc = await open_message_from_file(file);

    const doc = msgc.content.document;
    const aboutMessage = get_about_message(msgc);
    bodyInnerID = String(msgc.content.windowGlobalChild.innerWindowId);
    aboutInnerID = String(aboutMessage.windowGlobalChild.innerWindowId);

    const before = doc.getElementById("before");
    const after = doc.getElementById("after");
    Assert.ok(before, "the body must contain #before");
    Assert.ok(after, "the body must contain #after");

    const imgs = doc.querySelectorAll("img");
    Assert.equal(
      imgs.length,
      1,
      "the referenced image must be rendered exactly once"
    );
    const img = imgs[0];

    await TestUtils.waitForCondition(
      () => img.complete,
      "waiting for the cid: image to finish loading"
    );
    Assert.greater(img.naturalWidth, 0, "the cid: image must have loaded");
    Assert.greater(img.naturalHeight, 0, "the cid: image must have loaded");
    Assert.ok(
      !img.src.startsWith("cid:"),
      `the cid: URL must be rewritten, got ${img.src}`
    );
    Assert.ok(
      img.src.includes("part="),
      `the image must load from a mailbox part URL, got ${img.src}`
    );

    Assert.ok(
      before.compareDocumentPosition(img) & Node.DOCUMENT_POSITION_FOLLOWING,
      "the image must be rendered after #before"
    );
    Assert.ok(
      img.compareDocumentPosition(after) & Node.DOCUMENT_POSITION_FOLLOWING,
      "the image must be rendered before #after"
    );

    const attachmentList =
      aboutMessage.document.getElementById("attachmentList");
    await TestUtils.waitForCondition(
      () => attachmentList.itemCount >= 3,
      "waiting for the attachment pane to list all three attachments"
    );

    Assert.equal(
      attachmentList.itemCount,
      3,
      "the cid: image and both attachments must stay in the attachment pane"
    );
    const names = [];
    for (let i = 0; i < attachmentList.itemCount; i++) {
      names.push(attachmentList.getItemAtIndex(i).attachment.name);
    }
    Assert.deepEqual(
      names.sort(),
      ["img1.png", "notes.html", "notes.txt"],
      "the attachment pane must keep the cid: image and both attachments"
    );
  } finally {
    try {
      consoleMessages = await stopListening();
    } finally {
      if (msgc) {
        await BrowserTestUtils.closeWindow(msgc);
      }
    }
  }

  // Scope errors that report an inner window to the message body and the
  // about:message window, so unrelated chrome errors cannot fail the test,
  // while errors that carry no inner window are still counted.
  const errors = consoleMessages.filter(
    msg =>
      msg.level === "error" &&
      (!("innerID" in msg) ||
        String(msg.innerID) === bodyInnerID ||
        String(msg.innerID) === aboutInnerID)
  );
  Assert.deepEqual(
    errors.map(
      msg => `${msg.filename}:${msg.lineNumber} ${msg.arguments.join(" ")}`
    ),
    [],
    "displaying the message must not log console errors"
  );

  // The console storage keeps captured messages alive until the next GC, which
  // leakcheck at shutdown would count. Drop our references once the assertions
  // are done.
  consoleMessages.length = 0;
});
