#!/bin/sh
# Builds the guest helpers for IPA installs (armv7, iOS 5.0 target = LC_UNIXTHREAD, stub libSystem; no iOS SDK needed)
# into <out>: appinstalld (signed with installd's allowedSPI entitlement, needs ldid), syslogd-wrap and appcompat.dylib.
set -e
# Xcode script phases do not inherit the workflow's GITHUB_PATH; find ldid in the system/Homebrew prefixes.
PATH="$HOME/.cargo/bin:/usr/local/bin:/opt/homebrew/bin:$PATH"
export PATH
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh <out dir>}
mkdir -p "$out"
for t in appinstalld syslogd-wrap; do
  extra=""
  if [ "$t" = appinstalld ]; then extra="$here/musiccoord.c"; fi
  xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -fblocks \
    "$here/$t.c" $extra "$here/start.s" -L"$here" -lSystem -lobjc -Wl,-e,start -o "$out/$t"
done
# uicache: the iOS 8+ jailbreak's (see uicache.c).
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -fblocks \
  "$here/uicache.c" "$here/start.s" -L"$here" -lSystem -lobjc -Wl,-e,start -o "$out/uicache"
ldid -S"$here/uicache.entitlements" "$out/uicache"
# iPhone OS 1/2 (armv6, pre-LC_DYLD_INFO dyld): <name>.armv6. ld no longer links armv6, so armv6 objects are linked
# as armv7 and fixed up after (armv6fix.py). r9 is reserved there (the thread pointer): -ffixed-r9.
o6=$(mktemp -d)
xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -c "$here/start6.s" -o "$o6/start.o"
for t in appinstalld syslogd-wrap; do
  xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot /dev/null -mno-thumb -ffixed-r9 -O1 -w -fblocks \
    -fno-stack-protector -c "$here/$t.c" -o "$o6/$t.o"
  python3 "$here/armv6fix.py" obj "$o6/$t.o" "$o6/start.o"
  extra=""
  if [ "$t" = appinstalld ]; then
    xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot /dev/null -mno-thumb -ffixed-r9 -O1 -w -fblocks \
      -fno-stack-protector -c "$here/musiccoord.c" -o "$o6/musiccoord.o"
    python3 "$here/armv6fix.py" obj "$o6/musiccoord.o"
    extra="$o6/musiccoord.o"
  fi
  xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -Wl,-no_pie \
    "$o6/$t.o" "$o6/start.o" $extra -L"$here" -lSystem -lobjc -Wl,-e,start -o "$out/$t.armv6"
  python3 "$here/armv6fix.py" bin "$out/$t.armv6"
done
# iOS 7+ arm64: the native 64-bit music helper and a 64-bit syslogd wrapper that starts it at boot. The wrapper
# replaces /usr/sbin/syslogd (real one at syslogd.real) and execs /usr/local/bin/musicimportd in a child.
o64=$(mktemp -d)
sed -e 's/armv7-ios/arm64-ios/g' -e 's/symbols: \[ dyld_stub_binder,/symbols: [ dyld_stub_binder, _bzero, ___udivti3,/' \
  "$here/libSystem.tbd" > "$o64/libSystem.tbd"
sed -e 's/armv7-ios/arm64-ios/g' "$here/libobjc.tbd" > "$o64/libobjc.tbd"
xcrun -sdk iphoneos clang -target arm64-apple-ios7.0 -isysroot /dev/null -nostdlib -O2 -w -fno-stack-protector \
  -DWRAP_CHILD='"/usr/local/bin/musicimportd"' "$here/syslogd-wrap.c" "$here/start64.s" \
  -L"$o64" -lSystem -lobjc -Wl,-e,start -o "$out/syslogd-wrap-arm64"
xcrun -sdk iphoneos clang -target arm64-apple-ios7.0 -isysroot /dev/null -nostdlib -O2 -w -fblocks -fno-stack-protector \
  "$here/musicimportd.c" "$here/musiccoord.c" "$here/start64.s" -L"$o64" -lSystem -lobjc -Wl,-e,start -o "$out/musicimportd-arm64"
rm -rf "$o64"
ldid -S"$here/appinstalld.entitlements" "$out/musicimportd-arm64"
ldid -S "$out/syslogd-wrap-arm64"
# iOS 9 arm64: the official AirTraffic/ATC helper (Rust, uses idevice + the OpenPod ATC protocol). The
# C helper above remains for iOS 7/8/10; the host seeds this binary only for iOS 9. Build it here so the
# Xcode script phase and the CI guest check both produce it. Missing cargo is a warning, not a build error.
if command -v cargo >/dev/null 2>&1; then
  rust_root=$(cd "$here/../../.." && pwd)
  export CARGO_TARGET_DIR="$rust_root/.build-rust-target"
  export IPHONEOS_DEPLOYMENT_TARGET=9.0
  export RUSTFLAGS="${RUSTFLAGS:-} -C link-arg=-miphoneos-version-min=9.0"
  ( cd "$here/openpod-musicd" && cargo build --release --target aarch64-apple-ios )
  # Rust's prebuilt iOS std objects carry a 10.0 minimum version, so the link takes 10.0 even with
  # -miphoneos-version-min=9.0. The helper only imports iOS 9 symbols (checked by the CI bind-table
  # test), so lower the load command to 9.0 before signing.
  xcrun vtool -set-build-version ios 9.0 9.3.5 -replace -output "$out/musicimportd-atc-arm64" "$CARGO_TARGET_DIR/aarch64-apple-ios/release/purplish-musicd"
  ldid -S"$here/appinstalld.entitlements" "$out/musicimportd-atc-arm64"
else
  echo "warning: cargo not found; the iOS 9 AirTraffic music helper is not built" >&2
fi


# jbme.armv6.dylib: JailbreakMe 2.0 on iOS 3.1.x (armv6 boards too; see jbme.c), linked the same way.
xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot /dev/null -mno-thumb -ffixed-r9 -O1 -w -fno-stack-protector \
  -c "$here/jbme.c" -o "$o6/jbme.o"
python3 "$here/armv6fix.py" obj "$o6/jbme.o"
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -dynamiclib \
  -install_name /usr/lib/purplish/jbme.dylib "$o6/jbme.o" -L"$here" -lSystem -lobjc -Wl,-undefined,dynamic_lookup \
  -Wl,-not_for_dyld_shared_cache \
  -o "$out/jbme.armv6.dylib"
python3 "$here/armv6fix.py" bin "$out/jbme.armv6.dylib"
# cydiaui.dylib: Cydia's pre-iOS 7 install button and 1x logo on iOS 3-6 (see cydiaui.c). Fat armv6 + armv7: iOS 3.1.x
# armv6 boards and armv7 devices share one file.
xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot /dev/null -mno-thumb -ffixed-r9 -O1 -w -fno-stack-protector \
  -c "$here/cydiaui.c" -o "$o6/cydiaui.o"
python3 "$here/armv6fix.py" obj "$o6/cydiaui.o"
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -dynamiclib \
  -install_name /usr/lib/purplish/cydiaui.dylib "$o6/cydiaui.o" -L"$here" -lSystem -lobjc -o "$o6/cydiaui.armv6.dylib"
python3 "$here/armv6fix.py" bin "$o6/cydiaui.armv6.dylib"
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -dynamiclib \
  -install_name /usr/lib/purplish/cydiaui.dylib "$here/cydiaui.c" -L"$here" -lSystem -lobjc -o "$o6/cydiaui.armv7.dylib"
lipo -create "$o6/cydiaui.armv6.dylib" "$o6/cydiaui.armv7.dylib" -output "$out/cydiaui.dylib"
rm -r "$o6"
# appcompat.dylib: per-app fixes, inserted into user apps (see appcompat.c)
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -dynamiclib \
  -install_name /usr/lib/purplish/appcompat.dylib "$here/appcompat.c" -L"$here" -lSystem -lobjc -o "$out/appcompat.dylib"
# fullscreen.dylib: apps fill a non-stock panel size (PURPLISH_SCREEN; see fullscreen.c)
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -dynamiclib \
  -install_name /usr/lib/purplish/fullscreen.dylib "$here/fullscreen.c" -L"$here" -lSystem -lobjc -Wl,-undefined,dynamic_lookup -Wl,-not_for_dyld_shared_cache -o "$out/fullscreen.dylib"
# jbme.dylib: JailbreakMe 3.0 in Safari on iOS 4.x (see jbme.c; 2.0 on iOS 3.1.x is jbme.armv6.dylib above): swaps the payload PDF for a host-side Cydia install
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w -dynamiclib \
  -install_name /usr/lib/purplish/jbme.dylib "$here/jbme.c" -L"$here" -lSystem -lobjc -Wl,-undefined,dynamic_lookup -Wl,-not_for_dyld_shared_cache -o "$out/jbme.dylib"
# tlsshim.dylib: TLS 1.3/1.2 for iOS 4.x guests (see tls/tlsshim.c): mbedTLS (external-sources/mbedtls) + the root list.
# Compiled against the SDK's C headers (types only), linked against the stub libSystem like the others. Skipped, with
# a warning, without the mbedtls checkout (tools/fetch-external-sources.sh): the other helpers do not need it.
root=$(cd "$here/../../.." && pwd)
mb="${MBEDTLS_SRC:-$root/external-sources/mbedtls}"   # MBEDTLS_SRC: a checkout elsewhere (worktrees have none)
if [ -f "$mb/library/ssl_tls.c" ]; then
  sdk=$(xcrun --sdk iphoneos --show-sdk-path)
  to="$out/tlsobj"; mkdir -p "$to"
  python3 -I "$root/native/tools/truststore/make_truststore.py" "$root/native/tools/truststore/roots.pem" "$to/roots.inc" >/dev/null
  tcc() { xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot "$sdk" -mno-thumb -O2 -w -fno-stack-protector \
    -D_FORTIFY_SOURCE=0 -I"$mb/include" -I"$to" -DMBEDTLS_CONFIG_FILE="\"$here/tls/mbedtls_config.h\"" "$@"; }
  for c in "$mb"/library/*.c; do
    o="$to/$(basename "$c" .c).o"
    [ "$o" -nt "$c" ] && [ "$o" -nt "$here/tls/mbedtls_config.h" ] || tcc -c "$c" -o "$o"
  done
  tcc -c "$here/tls/tlsshim.c" -o "$to/tlsshim.o.main"
  xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -dynamiclib -Wl,-dead_strip \
    -install_name /usr/lib/purplish/tlsshim.dylib "$to/tlsshim.o.main" "$to"/*.o -L"$here" -lSystem -lgcc_s.1 \
    -o "$out/tlsshim.dylib"
  # tlsshim.armv6.dylib: the same for iOS 3.1.x (armv6 boards too), linked as the armv6 helpers above are.
  to6="$out/tlsobj6"; mkdir -p "$to6"
  tcc6() { xcrun -sdk iphoneos clang -target armv6-apple-ios3.0 -isysroot "$sdk" -mno-thumb -ffixed-r9 -O2 -w \
    -fno-stack-protector -D_FORTIFY_SOURCE=0 -I"$mb/include" -I"$to" -DMBEDTLS_CONFIG_FILE="\"$here/tls/mbedtls_config.h\"" "$@"; }
  for c in "$mb"/library/*.c; do
    o="$to6/$(basename "$c" .c).o"
    [ "$o" -nt "$c" ] && [ "$o" -nt "$here/tls/mbedtls_config.h" ] || { tcc6 -c "$c" -o "$o" && python3 "$here/armv6fix.py" obj "$o"; }
  done
  tcc6 -c "$here/tls/tlsshim.c" -o "$to6/tlsshim.o.main"
  python3 "$here/armv6fix.py" obj "$to6/tlsshim.o.main"
  xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -dynamiclib -Wl,-dead_strip \
    -install_name /usr/lib/purplish/tlsshim.dylib "$to6/tlsshim.o.main" "$to6"/*.o -L"$here" -lSystem -lgcc_s.1 \
    -o "$out/tlsshim.armv6.dylib"
  python3 "$here/armv6fix.py" bin "$out/tlsshim.armv6.dylib"
  # tlsshim.ios7.dylib: iOS 7+ on A7 (5s): arm64 slice for the 64-bit system apps + the armv7 slice above for 32-bit apps.
  # Linked against an arm64 copy of the stub libSystem (same exports; no libgcc_s helpers on arm64).
  to64="$out/tlsobj64"; mkdir -p "$to64"
  # bzero (libsystem_c) and __udivti3 (libcompiler_rt) only arm64 code calls; both are in iOS 7's libSystem.
  sed -e 's/armv7-ios/arm64-ios/g' -e 's/symbols: \[ dyld_stub_binder,/symbols: [ dyld_stub_binder, _bzero, ___udivti3,/' \
    "$here/libSystem.tbd" > "$to64/libSystem.tbd"
  tcc64() { xcrun -sdk iphoneos clang -target arm64-apple-ios7.0 -isysroot "$sdk" -O2 -w -fno-stack-protector \
    -fno-stack-check -D_FORTIFY_SOURCE=0 -I"$mb/include" -I"$to" -DMBEDTLS_CONFIG_FILE="\"$here/tls/mbedtls_config.h\"" "$@"; }
  for c in "$mb"/library/*.c; do
    o="$to64/$(basename "$c" .c).o"
    [ "$o" -nt "$c" ] && [ "$o" -nt "$here/tls/mbedtls_config.h" ] || tcc64 -c "$c" -o "$o"
  done
  tcc64 -c "$here/tls/tlsshim.c" -o "$to64/tlsshim.o.main"
  xcrun -sdk iphoneos clang -target arm64-apple-ios7.0 -isysroot /dev/null -nostdlib -dynamiclib -Wl,-dead_strip \
    -install_name /usr/lib/purplish/tlsshim.dylib "$to64/tlsshim.o.main" "$to64"/*.o -L"$to64" -lSystem \
    -o "$to64/tlsshim.arm64.dylib"
  lipo -create "$out/tlsshim.dylib" "$to64/tlsshim.arm64.dylib" -output "$out/tlsshim.ios7.dylib"
else
  rm -f "$out/tlsshim.dylib" "$out/tlsshim.armv6.dylib" "$out/tlsshim.ios7.dylib"
  echo "build.sh: warning: no $mb (tools/fetch-external-sources.sh): no tlsshim.dylib, iOS 4 HTTPS stays TLS 1.0" >&2
fi
command -v ldid >/dev/null || { echo "build.sh: ldid not found (brew install ldid): appinstalld needs its entitlement" >&2; exit 1; }
ldid -S"$here/appinstalld.entitlements" "$out/appinstalld"
# armv6 too (iOS 3.0 on the 3G runs it): without com.apple.itunesstored.private, itunesstored ignores its
# ISMessageAddDownload and the App Store path (placeholder icon + progress) never starts.
ldid -S"$here/appinstalld.entitlements" "$out/appinstalld.armv6"
ldid -S "$out/appcompat.dylib"
ldid -S "$out/fullscreen.dylib"
[ ! -f "$out/tlsshim.dylib" ] || ldid -S "$out/tlsshim.dylib"
[ ! -f "$out/tlsshim.armv6.dylib" ] || ldid -S "$out/tlsshim.armv6.dylib"
ldid -S "$out/jbme.dylib"
ldid -S "$out/jbme.armv6.dylib"
ldid -S "$out/cydiaui.dylib"
