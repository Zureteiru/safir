// Build a signed, fixed-size manifest. Upload assets before advancing the Worker.
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const crypto = require('node:crypto');
const root = path.resolve(__dirname, '..');
const version = process.argv[2];
if (!/^20\d{8}$/.test(version)) throw Error('Use a YYYYMMDDNN version');
const out = path.join(root, 'dist', 'dictionaries-' + version);
fs.mkdirSync(out, {recursive:true});
const read = file => fs.readFileSync(path.join(root, file));
if (JSON.parse(read('dist/pitch-sources.json')).length)
    throw Error('Public packs must be built without personal Yomitan dictionaries');
const key = crypto.createPrivateKey(fs.readFileSync(path.join(os.homedir(), '.safir', 'fix_signing_key.pem')));
const pub = Buffer.from(read('include/safir_fix_pubkey.h').toString().match(/0x[\da-f]{2}/gi).map(Number));
if (!crypto.createPublicKey(key).export({format:'der',type:'spki'}).subarray(-32).equals(pub))
    throw Error('Signing key does not match Safir');
const credits = ['tools/dictionary-license.txt','tools/pitch-license.txt','dist/unidic-license.txt']
    .map(f => read(f).toString().trim()).join('\n\n') + '\n';
const body = Buffer.alloc(8 + 3 * 36);
body.write('SD01');
body.writeUInt32LE(Number(version), 4);
for (const [i, file] of ['dict.bin','pitch.bin','credits.txt'].entries()) {
    const bytes = i === 2 ? Buffer.from(credits) : read('dist/' + file);
    const hash = crypto.createHash('sha256').update(bytes).digest();
    body.writeUInt32LE(bytes.length, 8 + 36*i);
    hash.copy(body, 12 + 36*i);
    fs.writeFileSync(path.join(out, file), bytes);
    console.log(file, bytes.length, hash.toString('hex'));
}
const sig = crypto.sign(null, body, key);
fs.writeFileSync(path.join(out,'manifest.bin'), Buffer.concat([sig, body]));
