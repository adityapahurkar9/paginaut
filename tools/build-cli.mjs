// Builds paginaut-cli.exe (cli/), the console program the Windows installer can add beside paginaut.exe for the
// command line, and puts it next to paginaut.exe, where the installer takes it from (src-tauri/windows/installer.nsi).
// Runs before bundling (tauri.conf.json build.beforeBundleCommand), so after paginaut.exe is built: in
// target/release, target/debug (tauri build --debug) or target/<triple>/… (--target). On Linux there's nothing to
// build (the .deb's /usr/bin/paginaut-cli is a script, src-tauri/linux/paginaut-cli).
import { execFileSync } from "node:child_process";
import { copyFileSync, existsSync, statSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

if (process.platform === "win32") {
  const root = join(dirname(fileURLToPath(import.meta.url)), "..");
  const target = join(root, "src-tauri", "target");
  // Its own target folder: always the small release build, whatever the app's profile.
  const own = join(target, "cli");
  execFileSync("cargo", ["build", "--release", "--manifest-path", join(root, "cli", "Cargo.toml"), "--target-dir", own], { stdio: "inherit" });
  const built = join(own, "release", "paginaut-cli.exe");
  const profile = process.env.TAURI_ENV_DEBUG === "true" ? "debug" : "release";
  const triple = process.env.TAURI_ENV_TARGET_TRIPLE;
  const places = [join(target, profile), ...(triple ? [join(target, triple, profile)] : [])];
  // Wherever this build's paginaut.exe is; with no hint, the folder with the newest one.
  let dirs = places.filter((d) => existsSync(join(d, "paginaut.exe")));
  if (!dirs.length) {
    const any = ["release", "debug"].flatMap((p) => [join(target, p), ...(triple ? [join(target, triple, p)] : [])]).filter((d) => existsSync(join(d, "paginaut.exe")));
    any.sort((a, b) => statSync(join(b, "paginaut.exe")).mtimeMs - statSync(join(a, "paginaut.exe")).mtimeMs);
    dirs = any.slice(0, 1);
  }
  if (!dirs.length) throw new Error("build-cli: no paginaut.exe built yet to put paginaut-cli.exe beside");
  for (const d of dirs) {
    copyFileSync(built, join(d, "paginaut-cli.exe"));
    console.log(`paginaut-cli.exe -> ${d}`);
  }
}
