// Fetches the WebRTC Android build dependencies once into a shared build cache
// directory used by every ABI's CMake configure (avoiding per-ABI clones).
// Run automatically by the Gradle assemble/build tasks:
//   node tools/prepare-android-webrtc.mjs <destDir>
import { execFileSync } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';

const dest = process.argv[2];
if (!dest) {
  console.error('usage: node tools/prepare-android-webrtc.mjs <destDir>');
  process.exit(2);
}
mkdirSync(dest, { recursive: true });

function run(args, cwd) {
  execFileSync(args[0], args.slice(1), { stdio: 'inherit', cwd });
}

const STAMP = join(dest, '.ie-webrtc-version');
const WANT = 'mbedtls-v3.6.8_libdatachannel-v0.23.2_p1';
const mbed = join(dest, 'mbedtls');
const dc = join(dest, 'datachannel');
if (existsSync(STAMP)) {
  if (readFileSync(STAMP, 'utf8').trim() !== WANT) {
    console.log('[webrtc] dependency version changed; refreshing sources...');
    rmSync(mbed, { recursive: true, force: true });
    rmSync(dc, { recursive: true, force: true });
  }
} else if (existsSync(mbed) || existsSync(dc)) {
  // Cache from before version stamps existed: keep it only when it already
  // matches the required mbedTLS version + ReadCallback patch.
  let ok = false;
  try {
    const info = readFileSync(join(mbed, 'include', 'mbedtls', 'build_info.h'), 'utf8');
    const dtls = readFileSync(join(dc, 'src', 'impl', 'dtlstransport.cpp'), 'utf8');
    ok = info.includes('"3.6.8"') && dtls.includes('return int(bufMin);');
  } catch { ok = false; }
  if (!ok) {
    rmSync(mbed, { recursive: true, force: true });
    rmSync(dc, { recursive: true, force: true });
  }
}
if (!existsSync(join(mbed, 'framework', 'CMakeLists.txt'))) {
  console.log('[webrtc] fetching mbedTLS v3.6.8...');
  if (!existsSync(join(mbed, 'CMakeLists.txt'))) {
    run(['git', 'clone', '--depth', '1', '--branch', 'v3.6.8',
      'https://github.com/Mbed-TLS/mbedtls.git', mbed]);
  }
  run(['git', '-C', mbed, 'submodule', 'update', '--init', '--depth', '1', 'framework']);
}

if (!existsSync(join(dc, 'deps', 'usrsctp', 'CMakeLists.txt')) ||
    !existsSync(join(dc, 'deps', 'libjuice', 'CMakeLists.txt')) ||
    !existsSync(join(dc, 'deps', 'plog', 'CMakeLists.txt'))) {
  console.log('[webrtc] fetching libdatachannel v0.23.2 + submodules...');
  if (!existsSync(join(dc, 'CMakeLists.txt'))) {
    run(['git', 'clone', '--depth', '1', '--branch', 'v0.23.2',
      'https://github.com/paullouisageneau/libdatachannel.git', dc]);
  }
  run(['git', '-C', dc, 'submodule', 'update', '--init', '--depth', '1',
    'deps/libjuice', 'deps/plog', 'deps/usrsctp']);
}
// libdatachannel v0.23.2's mbedTLS ReadCallback returns the buffer capacity
// instead of the received datagram size. With mbedTLS 3.6.6+ handshake
// reassembly this parses beyond valid data; apply the upstream fix
// (libdatachannel PR #1564) to the fetched source.
const dtls = join(dc, 'src', 'impl', 'dtlstransport.cpp');
if (existsSync(dtls)) {
  const src = readFileSync(dtls, 'utf8');
  const fixed = src.replace(
    'auto bufMin = std::min(len, size_t(message->size()));\n\t\t\tstd::memcpy(buf, message->data(), bufMin);\n\t\t\treturn int(len);',
    'auto bufMin = std::min(len, size_t(message->size()));\n\t\t\tstd::memcpy(buf, message->data(), bufMin);\n\t\t\treturn int(bufMin);',
  );
  if (fixed !== src) {
    writeFileSync(dtls, fixed);
    console.log('[webrtc] patched libdatachannel mbedTLS ReadCallback length');
  }
}
writeFileSync(STAMP, WANT + '\n');
console.log('[webrtc] dependencies ready in', dest);
