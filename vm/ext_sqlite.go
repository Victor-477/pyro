// Links the SQLite driver (pure Go, no cgo: it cross-compiles like the rest).
package main

import _ "modernc.org/sqlite"

func init() { sqliteDriver = "sqlite" }
