// SPDX-License-Identifier: GPL-2.0-or-later
//! What a helper may still do once it has opened what it needs.

use guesthouse_jail::macos::{self, OFF, VARIABLE, plans};
use std::io;
use std::path::{Path, PathBuf};

/// Only an explicit opt-out lets the keeper run without its sandbox. Return the spelling
/// it can unlink without having to read a link such as /tmp on the way.
pub fn keeper(socket: &Path) -> io::Result<PathBuf> {
    if !macos::wanted() {
        eprintln!("pvg-host: keeper: running without a sandbox ({VARIABLE}={OFF})");
        return Ok(socket.to_owned());
    }
    let socket = macos::resolve(&std::path::absolute(socket)?)?;
    macos::apply(&plans::keeper(&socket)).map_err(io::Error::other)?;
    eprintln!("pvg-host: keeper: running in a sandbox");
    Ok(socket)
}
