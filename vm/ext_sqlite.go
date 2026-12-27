// Links the SQLite driver (pure Go, no cgo: it cross-compiles like the rest).
package main

import (
	"database/sql"

	"modernc.org/sqlite"
)

func init() {
	sqliteDriver = "sqlite"
	forbidAttach = func(c *sql.Conn) error {
		const limitAttached = 7 // SQLITE_LIMIT_ATTACHED
		_, err := sqlite.Limit(c, limitAttached, 0)
		return err
	}
}
