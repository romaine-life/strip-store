//! strip-owner's side of the strip's data in Rust, as the Go package `stripstore` beside it
//! in this repository is (ATT-102): the SQLite store of which conversation holds which pull
//! request and how each lands and is delivered, and the server that answers
//! strip-protocol's call over strip-owner's socket. The database's tables and columns and
//! every JSON value in them are the Go's, so a Go and a Rust program read and write the same
//! file.
//!
//! - [`Store::open`] and [`Store`]: the records on disk.
//! - [`Server::new`] and [`Server`]: answers each request ([`Server::dispatch`]), holds and
//!   wakes; [`ServerLocal`] is strip-protocol's `Local`, so strip-owner answers its own calls.
//! - [`listen`] and [`label_socket`]: the socket, labelled so a Claude session's
//!   Low-integrity tools reach it only for what they may ask.
//! - [`take_lock`], [`Store::import`] and the approval, run, cursor and ticket records only
//!   strip-owner reads.

mod api;
mod import;
mod lowpeer;
mod server;
mod store;
mod sys;

#[cfg(test)]
mod tests;

pub use api::*;
pub use server::{HideCheck, Hooks, Server, ServerLocal, hold_sentence};
pub use store::{Store, ticket_text};
pub use strip_protocol::Error;
pub use sys::{Listener, label_socket, listen, take_lock};
