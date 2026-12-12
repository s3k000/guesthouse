// SPDX-License-Identifier: GPL-2.0-or-later
fn main() {
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        println!("cargo:rerun-if-changed=src/usb_registry.m");
        cc::Build::new().file("src/usb_registry.m").flag("-fobjc-arc").compile("guesthouse_usb_registry");
        println!("cargo:rustc-link-lib=framework=IOKit");
        println!("cargo:rustc-link-lib=framework=Foundation");
    }
}
