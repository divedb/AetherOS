# API documentation comment style

How public interfaces in this repository are documented. The reference
implementation is `include/aether/fs.h` — match it when adding or changing a
public declaration.

## The format

Public declarations in headers use Doxygen-style `///` comments made of three
tags:

- `/// \brief` — one line, third person, saying what the function does and
  anything essential to using it correctly (blocking, locking, ownership).
- `/// \param[name] ...` — one line per parameter, using a direction tag:
  `[in]`, `[out]`, or `[in,out]`. Parameters that are only ever `NULL`-able
  conventions (like `const cred_t *cred`) say what `NULL` means.
- `/// \return` — the success value first, then every distinguishable error.
  Where errors are negative errnos, name the ones callers actually branch on
  rather than writing "or an error".

```c
/// \brief Resolve `path` and open it per `flags`.
///
/// The path is walked once with the caller's credentials: each directory
/// entered must grant search permission, and the final node must permit the
/// access the flags request.
/// \param path   absolute or cwd-relative path.
/// \param flags  VFS_O_* combination.
/// \param cred   credentials to check against; NULL means kernel context.
/// \param out    receives the description with one reference for the caller.
/// \return 0 on success, or a negative `VFS_E*`.
int vfs_open_file(const char *path, int flags, const cred_t *cred,
                  vfs_file_t **out);
```

A `\brief` may be followed by further `///` paragraphs for contracts that do
not fit the tags (ordering guarantees, why an operation acts on a descriptor
rather than a path). Longer notes can use `/// \note`, and ABI constraints
worth flagging in review use `/// \warning` — see `vfs_stat_t` for an example.

## Types and constants

- Files start with a `/// \file` block: a `\brief` plus the architectural
  context a reader needs before any individual declaration makes sense.
- Enums get a `/// \brief`; each enumerator gets a trailing `///<` comment.
- Macros and `#define`d constants get a one-line `///`.
- Struct members take trailing `///<` comments when the name alone does not
  say what the field holds or who guards it.

## What stays a plain comment

Doxygen tags are for the API reference — the *what* and *how to use*. The
repository's `/* ... */` blocks explaining *why* code is the way it is
(audit findings, races a lock ordering prevents, bugs a check fixes) are
implementation commentary and stay plain comments inside `.c` files (and as
non-doc comments in headers, like the path-operations preamble in `vfs.h`).
Do not convert those; a `\param` list cannot hold them and should not try.

## Rules of thumb

1. Every externally-visible function declared in a header gets all three
   tags (`\return` omitted only for `void`).
2. Static functions inside a `.c` file do not need the tags — a plain
   comment is fine there; the tags are the published contract.
3. Document behavior, not implementation: "returns -VFS_EACCES without
   write+search on the containing directory", not "calls ops->create".
4. When you change what a documented function does, change its comment in
   the same commit — a stale `\return` is worse than none.
5. Tooling: the style renders correctly under Doxygen without config, but
   nothing currently runs it in CI; it is for humans first. Adding a
   Doxyfile later requires no source changes.
