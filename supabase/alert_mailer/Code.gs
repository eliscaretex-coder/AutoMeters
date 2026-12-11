// =============================================================================
//  AutoMeters alert mailer (Google Apps Script)
//
//  Supabase calls this web app when a meter or an Atom is silent for too long
//  (see supabase/migrations/20261211000001_silence_alert.sql). It sends the
//  e-mail from the Gmail account that owns this script.
//
//  Set up: https://script.google.com > New project > paste this file > set TO
//  and SECRET below > Deploy > New deployment > "Web app", Execute as "Me",
//  Who has access "Anyone" > Deploy > allow access > copy the Web app URL.
//  Then put the URL and the SECRET in Supabase Vault (end of the SQL file).
//
//  Only TO gets e-mails, whatever the request says, so the SECRET leaking
//  could at worst send you extra alerts. Gmail allows ~100 e-mails a day from
//  a script: far more than these alerts need.
// =============================================================================

const TO = 'you@gmail.com';                       // who gets the alerts
const SECRET = 'CHANGE-ME-to-a-long-random-text'; // same as alert_mailer_key in Supabase Vault

function doPost(e) {
  let d;
  try {
    d = JSON.parse(e.postData.contents);
  } catch (err) {
    return reply({ ok: false, error: 'json' });
  }
  if (!d || d.key !== SECRET || SECRET.indexOf('CHANGE-ME') === 0) return reply({ ok: false, error: 'key' });
  const subject = String(d.subject || 'AutoMeters').slice(0, 200);
  const text = String(d.text || '').slice(0, 20000);
  MailApp.sendEmail(TO, subject, text, { name: 'AutoMeters' });
  return reply({ ok: true });
}

// Run this once from the editor (Run > testMail) to allow Gmail and check it works.
function testMail() {
  MailApp.sendEmail(TO, 'AutoMeters: test from the script', 'The alert mailer can send e-mails.', { name: 'AutoMeters' });
}

function reply(o) {
  return ContentService.createTextOutput(JSON.stringify(o)).setMimeType(ContentService.MimeType.JSON);
}
