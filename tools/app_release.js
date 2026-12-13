// Sign a software update: dist/app-<version>/{safir.ovl,safir-manifest.bin}.
// Raise SAFIR_APP_VERSION in include/safir_version.h and build first. The signing key stays on
// the maintainer's PC. Publish both files in a GitHub release marked latest. See server/README.md for the tag mapping.
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const crypto = require('node:crypto');
const root = path.resolve(__dirname, '..');
const version = process.argv[2];
if (!/^20\d{8}$/.test(version)) throw Error('Use a YYYYMMDDNN version');
const read = file => fs.readFileSync(path.join(root, file));
const header = read('include/safir_version.h').toString().match(/SAFIR_APP_VERSION\s+(\d+)/);
if (!header || header[1] !== version) throw Error('include/safir_version.h says ' + (header && header[1]));
const ovl = read('dist/safir.ovl');
if (!ovl.includes(Buffer.from('SAFIR_APP_VERSION=' + version + '\0')))
    throw Error('dist/safir.ovl was not built with version ' + version + ': run build_switch.ps1');
const key = crypto.createPrivateKey(fs.readFileSync(path.join(os.homedir(), '.safir', 'fix_signing_key.pem')));
const pub = Buffer.from(read('include/safir_fix_pubkey.h').toString().match(/0x[\da-f]{2}/gi).map(Number));
if (!crypto.createPublicKey(key).export({format:'der',type:'spki'}).subarray(-32).equals(pub))
    throw Error('Signing key does not match Safir');
const body = Buffer.alloc(8 + 36);
body.write('SA01');
body.writeUInt32LE(Number(version), 4);
body.writeUInt32LE(ovl.length, 8);
const hash = crypto.createHash('sha256').update(ovl).digest();
hash.copy(body, 12);
const sig = crypto.sign(null, body, key);
const out = path.join(root, 'dist', 'app-' + version);
fs.mkdirSync(out, {recursive:true});
fs.writeFileSync(path.join(out, 'safir.ovl'), ovl);
fs.writeFileSync(path.join(out, 'safir-manifest.bin'), Buffer.concat([sig, body]));
console.log('safir.ovl', ovl.length, hash.toString('hex'));
