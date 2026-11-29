/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Characterization test for multipart/related cid: substitution.
 *
 * It pins the existing behaviour that a `cid:` URL in the HTML body of a
 * multipart/related message is rewritten to the mailbox part URL of the
 * referenced sibling, so the shared MimeCidMap refactor can move the logic
 * without changing multipart/related output.
 */

var {
  MessageGenerator,
  SyntheticMessageSet,
  SyntheticPartLeaf,
  SyntheticPartMultiRelated,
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

add_task(async function test_related_cid_is_substituted() {
  const html = new SyntheticPartLeaf(
    '<p>BEFORE</p><img src="cid:img1@test"><p>AFTER</p>',
    { contentType: "text/html", format: "" }
  );
  const image = new SyntheticPartLeaf("PNGDATA", {
    contentType: "image/png",
    contentId: "img1@test",
    encoding: "base64",
    format: "",
  });
  const related = new SyntheticPartMultiRelated([html, image]);

  const synMsg = msgGen.makeMessage({ bodyPart: related });
  const synSet = new SyntheticMessageSet([synMsg]);
  await messageInjection.addSetsToFolders([inbox], [synSet]);

  const data = await streamMessage(synSet.getMsgURI(0));
  Assert.ok(!data.includes('src="cid:img1@test"'), "cid: must be replaced");
  Assert.ok(/src="[^"]*part=[\d.]+/.test(data), "must use a mailbox part URL");
  Assert.ok(
    data.includes("BEFORE") && data.includes("AFTER"),
    "surrounding HTML must be preserved"
  );
});

add_task(async function test_related_content_location_is_substituted() {
  const html = new SyntheticPartLeaf(
    '<p>BEFORE</p><img src="rel/image.png"><p>AFTER</p>',
    { contentType: "text/html", format: "" }
  );
  const image = new SyntheticPartLeaf("PNGDATA", {
    contentType: "image/png",
    encoding: "base64",
    extraHeaders: { "Content-Location": "rel/image.png" },
    format: "",
  });
  const related = new SyntheticPartMultiRelated([html, image]);

  const synMsg = msgGen.makeMessage({ bodyPart: related });
  const synSet = new SyntheticMessageSet([synMsg]);
  await messageInjection.addSetsToFolders([inbox], [synSet]);

  const data = await streamMessage(synSet.getMsgURI(0));
  Assert.ok(
    !data.includes('src="rel/image.png"'),
    "relative Content-Location URL must be replaced"
  );
  Assert.ok(/src="[^"]*part=[\d.]+/.test(data), "must use a mailbox part URL");
  Assert.ok(
    data.includes("BEFORE") && data.includes("AFTER"),
    "surrounding HTML must be preserved"
  );
});
