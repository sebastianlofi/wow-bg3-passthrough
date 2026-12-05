#!/usr/bin/env bash
# wowbg3-server.sh: the portable WoW server, no Docker. One folder holds
# the programs (mangosd, realmd, the data extractors, a MariaDB, all built for glibc 2.31 so they run
# on the host and in Steam's sniper runtime) and, under var/, everything it makes: the database, the
# configs, the server data generated from the player's own WoW files, logs and the console pipe.
#
#   wowbg3-server.sh init WOW_DIR         first run: data from WOW_DIR/Data (maps, vmaps, dbc, ~25 s),
#                                         the database SQL unpacked from the pack next to this file (sqlpack/,
#                                         fetch-sql.py, checked against sql.lock; no network), databases (world
#                                         import ~3 min), configs, ports. WOWBG3_SQL_DIR: a folder with the SQL
#                                         already made (fetch-sql.py fetch), used in place of the pack
#   wowbg3-server.sh start | stop | status
#   wowbg3-server.sh account NAME PASS [GMLEVEL]   a game account (console `account create`)
#   wowbg3-server.sh console 'CMD' [SECONDS]       one line to mangosd's console; prints what it logs
#   wowbg3-server.sh mmtile MAP X Y [W]   build that movement tile if missing (MoveMapGenerator --tile),
#                                         then load it into the running server (.wowbg3 mmtile). W x0,y0,x1,y1:
#                                         only those sub-tiles (0-24), as MMMYYXX.part.mmtile, which the server
#                                         takes until the whole tile is built (then swapped for it)
#   wowbg3-server.sh mmtiles MAP X Y [R]  the same for the (2R+1)^2 tiles around X, Y (default R 1)
#   wowbg3-server.sh run WOW_DIR          the release's way (the launcher plugin's
#                                         [server] child): init on the first run, start, stay in the
#                                         foreground; SIGTERM or SIGINT stops it cleanly (saveall, exit 0);
#                                         exit 1 when a daemon dies. Status in var/run/state: init, starting,
#                                         running, stopping, stopped, failed; during init var/run/progress says
#                                         the step (one line), and a failed one says why in var/run/error.
#
# var/ is WOWBG3_SERVER_VAR when set (the release: Mods/WOW-BG3/data/server), else this folder's var/.
#
# No TCP ports: the world and logon servers and MariaDB each listen on a socket file (in var/run, or a shorter folder
# below). Several copies run side by side, each with its own var/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
V="${WOWBG3_SERVER_VAR:-$ROOT/var}"
RUN="$V/run"
# MariaDB's socket: var/run/mariadb.sock, unless that path is longer than a socket's 107 bytes (the release's var/ is
# deep in BG3's profile: Mods/WOW-BG3/data/server); then the first of the launcher's runtime folder (WOWBG3_SHM, a
# tmpfs), XDG_RUNTIME_DIR and /tmp where it fits (WOWBG3_SHM itself is as deep as var/ when the launcher had to fall
# back to the data folder), one socket per var/ (its path's hash). Written to run/socket for the tools
# (wowserver.db_socket).
# The same rule names the world and logon servers' sockets (world.sock, auth.sock): they listen on socket files, not
# on TCP ports (vmangos patch 0035, BindIP "unix:PATH"; benilla reaches them by WOW_BG3_WORLD_SOCKET and
# WOW_BG3_LOGON_SOCKET), so nothing of the server listens on the network.
# md5 of standard input in hex: md5sum on Linux, md5 on macOS (which has no md5sum); the same digits on both, as
# wowbg3_server.py's hashlib.md5 gives them.
md5hex() { if command -v md5sum >/dev/null 2>&1; then md5sum | cut -c1-32; else md5 -q; fi; }
sock_path() {
    local s="$RUN/$1.sock" d
    if [ "${#s}" -gt 100 ]; then
        for d in "${WOWBG3_SHM:-}" "${XDG_RUNTIME_DIR:-}" /tmp; do
            [ -n "$d" ] || continue
            s="$d/$1-$(printf %s "$V" | md5hex | cut -c1-8).sock"
            [ "${#s}" -gt 100 ] || break
        done
    fi
    [ "${#s}" -le 107 ] || { echo "wowbg3-server: no socket path for $1 under 108 bytes ($s)" >&2; exit 1; }
    printf %s "$s"
}
SOCK="$(sock_path mariadb)"
WORLD_SOCK="$(sock_path world)"
AUTH_SOCK="$(sock_path auth)"
# The realm list's port is only the realm's label now (benilla goes to world.sock); kept for a client without it.
WORLD_PORT="${WOWBG3_WORLD_PORT:-8105}"
export LD_LIBRARY_PATH="$ROOT/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"   # Linux; the macOS programs carry an rpath
MAC=0; [ "$(uname -s)" = Darwin ] && MAC=1
FOREVER=infinity; [ "$MAC" = 1 ] && FOREVER=2147483647   # macOS sleep takes no "infinity"
# The core passes no socket path to the client library (host "." only switches to a socket), so
# libmariadb's own default is pointed at ours.
export MYSQL_UNIX_PORT="$SOCK"
MDB="$ROOT/mariadb"
# MariaDB's scripts (mariadb-install-db) break on a folder with spaces, and the release and its var/ sit in BG3's
# "Larian Studios/Baldur's Gate 3/Mods": then MariaDB is reached through a link in var/ (made where the server runs:
# init and start), and its install script is run from var/ with paths relative to it, which have none.
mdb_link() {
    case "$ROOT$V" in
        *[[:space:]\'\"]*)
            mkdir -p "$V"
            case "$V" in
                *[[:space:]\'\"]*)   # var/ has them too (a project folder under "My Stuff"): the user's own temp folder,
                    # one link name per server folder
                    local t="${TMPDIR:-/tmp}"; t="${t%/}/wowbg3-mariadb-$(id -u)-$(printf '%s' "$ROOT" | cksum | cut -d' ' -f1)"
                    case "$t" in *[[:space:]\'\"]*) die "no folder without spaces for MariaDB's base link ($t)";; esac
                    ln -sfn "$ROOT/mariadb" "$t"; MDB="$t";;
                *) ln -sfn "$ROOT/mariadb" "$V/mariadb-base"; MDB="$V/mariadb-base";;
            esac;;
    esac
}

say() { echo "wowbg3-server: $*"; }
# A command with a time limit in seconds: coreutils' timeout, or perl's alarm where there is none (macOS).
within() { if command -v timeout >/dev/null 2>&1; then timeout "$@"; else perl -e 'alarm shift; exec @ARGV or die' "$@"; fi; }
die() { echo "wowbg3-server: $*" >&2; exit 1; }
# The first start's step for the launcher's status (wowbg3-coord.py: run/coord.json Detail), and why it failed.
# (a temporary file of the writer's own: the maps and the database are made side by side and both report)
# (mktemp, not $BASHPID: macOS's /bin/bash is 3.2, which has no BASHPID, and under set -u the first start stopped there)
progress() { mkdir -p "$RUN"; local t; t=$(mktemp "$RUN/progress.tmp.XXXXXX") && echo "$1" > "$t" && mv -f "$t" "$RUN/progress"; }
fail() { mkdir -p "$RUN"; echo "$*" > "$RUN/error"; die "$*"; }
# The release's python (python/ beside server/), else the runtime's.
PY="$ROOT/../python/bin/python3"; [ -x "$PY" ] || PY=python3
[ -z "${WOWBG3_PYTHON:-}" ] || PY=$WOWBG3_PYTHON   # a build's python (dbpack: the one with zstandard)
# Whether pid $2 is the $1 this server folder started for this var/: told by its own command line (the
# program and its config or data folder, as start() and db_start() pass them) and, for the console holder, by
# the console pipe it holds open. Not by name: mangosd and realmd call their main thread mangosd-main and
# realmd-main in /proc/PID/comm (the name check took the running server for a left-over pid file, so stop()
# skipped its saveall and the sweep killed it), and another copy of the server has the same names. A
# finished process (gone, or a zombie with no command line) is not ours.
ours() {
    local cmd
    if [ "$MAC" = 1 ]; then   # no /proc: ps prints the arguments space-joined; the trailing space matches /proc's form
        cmd=$(ps -o command= -p "$2" 2>/dev/null) || return 1; cmd="$cmd "
    else
        cmd=$(tr '\0' ' ' 2>/dev/null < "/proc/$2/cmdline") || return 1   # 2> first: a gone pid's error stays out of the log
    fi
    case "$1:$cmd" in
        mangosd:*"$ROOT/bin/mangosd -c $V/etc/mangosd.conf "*) return 0 ;;
        realmd:*"$ROOT/bin/realmd -c $V/etc/realmd.conf "*) return 0 ;;
        mariadb:*"/bin/mariadbd "*" --datadir=$V/db "*) return 0 ;;
        console-holder:"sleep $FOREVER ")
            [ -p "$RUN/console" ] && [ "$(fd1_path "$2")" = "$(readlink -f "$RUN/console")" ] ;;
        *) return 1 ;;
    esac
}
# The file a process's standard output is (Linux: /proc; macOS: lsof).
fd1_path() {
    if [ "$MAC" = 1 ]; then local f; f=$(lsof -a -p "$1" -d 1 -Fn 2>/dev/null | sed -n 's/^n//p' | head -1); [ -n "$f" ] && readlink -f "$f"
    else readlink -f "/proc/$1/fd/1" 2>/dev/null; fi
}
alive() { [ -f "$RUN/$1.pid" ] && ours "$1" "$(cat "$RUN/$1.pid")"; }
# A pid file left by a game that was killed: this start runs in a new container, whose low pids are handed out
# again, so such a file can name a live process that is something else. A plain `kill -0` would then say a server
# that is not running is, and it would never be started (the character stays "online", benilla waits at the realm
# list). Such a file goes; one that names the live process we started stays.
stale_pids() {
    local p pid
    for p in mangosd realmd console-holder mariadb; do
        [ -f "$RUN/$p.pid" ] || continue
        pid=$(cat "$RUN/$p.pid")
        ours "$p" "$pid" || { say "$p's pid file names pid $pid, which is not our $p: left over"; rm -f "$RUN/$p.pid"; }
    done
}
secret() { grep "^$1=" "$V/secrets.env" | cut -d= -f2; }
sql() { "$MDB/bin/mariadb" --socket="$SOCK" -uroot -p"$(secret ROOT_PASS)" "$@"; }

db_start() {
    mdb_link
    alive mariadb && return 0
    mkdir -p "$RUN" "$V/logs" "$(dirname "$SOCK")"
    echo "$SOCK" > "$RUN/socket"
    "$MDB/bin/mariadbd" --no-defaults --basedir="$MDB" --datadir="$V/db" --socket="$SOCK" \
        --skip-networking --pid-file="$RUN/mariadb.pid" --log-error="$V/logs/mariadb.err" \
        --innodb-buffer-pool-size=256M --max-connections=50 --character-set-server=utf8mb3 \
        --collation-server=utf8mb3_general_ci > /dev/null 2>&1 &
    for _ in $(seq 1 60); do [ -S "$SOCK" ] && alive mariadb && return 0; sleep 0.5; done
    die "MariaDB did not start (see var/logs/mariadb.err)"
}
db_stop() {
    alive mariadb || return 0
    kill "$(cat "$RUN/mariadb.pid")" 2>/dev/null || true   # gone since the line above: stopped is what was wanted
    for _ in $(seq 1 120); do alive mariadb || return 0; sleep 0.5 || true; done
    die "MariaDB did not stop"
}

# key = value lines of a dist config set to ours (every key must exist once).
set_conf() {
    local file="$1"; shift
    python3 - "$file" "$@" <<'PY'
import re, sys
path, pairs = sys.argv[1], sys.argv[2:]
text = open(path).read()
for pair in pairs:
    key, value = pair.split('=', 1)
    text, n = re.subn(r'^' + re.escape(key) + r'\s*=.*$', key + ' = ' + value, text, flags=re.M)
    if n != 1:
        sys.exit('config key %s found %d times' % (key, n))
open(path, 'w').write(text)
PY
}

# Server data from the player's own WoW files (read only; nothing of it is shipped).
make_data() {
    local wow=$1
    say "generating maps, vmaps and dbc from $wow/Data"
    progress "Making the server's maps from your WoW files"
    local t0=$SECONDS w="$V/data/work"
    rm -rf "$w"; mkdir -p "$w"; ln -s "$(cd "$wow" && pwd)/Data" "$w/Data"
    # The maps and the collision models side by side (they read the same files and write their own folders):
    # one after the other they took 16 s of the first loading screen.
    ( cd "$w" && "$ROOT/bin/Extractors/MapExtractor" --silent > "$V/logs/extract-maps.log" 2>&1 ) & local mp=$!
    ( cd "$w" && "$ROOT/bin/Extractors/VMapExtractor" --silent > "$V/logs/extract-vmaps.log" 2>&1 )
    ( cd "$w" && mkdir -p vmaps && "$ROOT/bin/Extractors/VMapAssembler" --silent > "$V/logs/assemble-vmaps.log" 2>&1 )
    wait "$mp"
    mv "$w/maps" "$w/vmaps" "$V/data/"
    mkdir -p "$V/data/5875" && mv "$w/dbc" "$V/data/5875/dbc"
    mkdir -p "$V/data/mmaps"
    rm -rf "$w"                                         # Data link and the vmap extractor's Buildings
    touch "$V/data/.complete"
    say "data ready in $((SECONDS - t0)) s"
}

# The four databases from the SQL in $2, through the command $1 (sql, or sql_open while root has no password yet).
import_sql() {
    local q=$1 S=$2
    for db in mangos characters realmd logs; do
        $q -e "CREATE DATABASE IF NOT EXISTS \`$db\` DEFAULT CHARSET utf8 COLLATE utf8_general_ci;"
    done
    say "importing the world database (a few minutes)"
    feed() { "$PY" "$ROOT/fetch-sql.py" feed "$1" --label "$2" --progress "$RUN/progress"; }
    feed "$S/world.sql" "Importing the world database" | $q mangos
    $q characters < "$S/characters.sql"
    $q realmd < "$S/logon.sql"
    $q logs < "$S/logs.sql"
    feed "$S/migrations/world_db_updates.sql" "Updating the world database" | $q mangos
    progress "Updating the other databases"
    $q characters < "$S/migrations/characters_db_updates.sql"
    $q realmd < "$S/migrations/logon_db_updates.sql"
    $q logs < "$S/migrations/logs_db_updates.sql"
}
sql_open() { "$MDB/bin/mariadb" --socket="$SOCK" -uroot "$@"; }

# MariaDB's empty data folder in $V/db, root without a password (normal authentication), and no account named after
# this machine (--cross-bootstrap: the data folder may go into a release, dbpack).
install_db() {
    mkdir -p "$V/db"
    mdb_link
    local mdb_rel="$MDB"; case "$MDB" in "$V"/*) mdb_rel="./${MDB#"$V"/}";; esac
    (cd "$V" && "$mdb_rel/scripts/mariadb-install-db" --no-defaults --basedir="$mdb_rel" --datadir=./db \
        --auth-root-authentication-method=normal --skip-test-db --cross-bootstrap) > "$V/logs/install-db.log" 2>&1
}

# dbpack OUT_DIR: at build time, the database a first start unpacks (dbpack.py says why). In a var/ of its own
# (WOWBG3_SERVER_VAR, a new folder): the SQL from the sqlpack (WOWBG3_SQL_PACK, as sql.lock pins it), imported as a
# first start without a ready-made database imports it,
# MariaDB stopped cleanly, its data folder packed. OUT_DIR goes into the release as server/dbpack.
dbpack() {
    local out="${1:?OUT_DIR}"
    [ ! -e "$V/db" ] || die "$V/db exists: dbpack wants a var/ of its own"
    mkdir -p "$V"/{run,logs}
    local S="$V/sql"
    "$PY" "$ROOT/fetch-sql.py" fetch "$S" --pack "${WOWBG3_SQL_PACK:-$ROOT/sqlpack}" --progress "$RUN/progress" --error "$RUN/error" \
        > "$V/logs/fetch-sql.log" 2>&1 || die "$(cat "$RUN/error" 2>/dev/null || echo "the world database could not be unpacked from the sqlpack")"
    install_db
    db_start
    import_sql sql_open "$S"
    # Nothing of the build machine goes into a release: install_db makes no account named after the host, and its
    # two passwordless roots by address (127.0.0.1, ::1) go, leaving the local root the first start gives a password.
    sql_open -e "DROP USER IF EXISTS 'root'@'127.0.0.1', 'root'@'::1'; FLUSH PRIVILEGES;"
    local others; others=$(sql_open -N -e "SELECT COUNT(*) FROM mysql.global_priv WHERE Host <> 'localhost' AND User <> 'PUBLIC'")
    [ "$others" = 0 ] || die "the data folder has $others account(s) not at localhost"
    # One pack for every system (wowbg3_server.py NAMES_PORTABLE says why): no name with a capital, no Windows device name.
    local bad; bad=$(sql_open -N -e "SELECT CONCAT(TABLE_SCHEMA, '.', TABLE_NAME) FROM information_schema.TABLES
        WHERE TABLE_SCHEMA NOT IN ('information_schema', 'performance_schema')
        AND (BINARY TABLE_NAME <> LOWER(TABLE_NAME) OR BINARY TABLE_SCHEMA <> LOWER(TABLE_SCHEMA)
        OR LOWER(TABLE_NAME) REGEXP '^(con|prn|aux|nul|com[1-9]|lpt[1-9])\$'
        OR LOWER(TABLE_SCHEMA) REGEXP '^(con|prn|aux|nul|com[1-9]|lpt[1-9])\$')")
    [ -z "$bad" ] || die "names one pack cannot carry to every system (a capital, or a Windows device name): $bad"
    local info version lctn; info=$(sql_open -N -B -e "SELECT VERSION(), @@lower_case_table_names"); read -r version lctn <<< "$info"
    sql_open -e "FLUSH PRIVILEGES; SET GLOBAL innodb_fast_shutdown = 0;"
    db_stop
    "$PY" "$ROOT/dbpack.py" pack "$V/db" "$out"
    "$PY" "$ROOT/fetch-sql.py" version > "$out/sql.version"
    local system=linux; [ "$MAC" = 1 ] && system=macos
    printf 'mariadb=%s\nsystem=%s\nlower_case_table_names=%s\nnames=lowercase\n' "$version" "$system" "$lctn" > "$out/pack.info"
    cat > "$out/SOURCE.md" <<'NOTE'
# The WoW server's database, ready made

`db.tar.*` is MariaDB's data folder holding the database of the vmangos project (https://github.com/vmangos,
GPL-2.0), imported unchanged: the world dump and the core's SQL with its updates, exactly the files `../sql.lock`
pins by address and sha256. Its source is that SQL, which this release carries beside it (`../sqlpack`, with its
own source note and licence); `../wowbg3-server.sh dbpack OUT_DIR` (or `../wowbg3_server.py dbpack OUT_DIR`) makes
this folder from it again. It holds no account, password or character. `pack.info` says which MariaDB made it.
NOTE
    say "database pack in $out (SQL $(cat "$out/sql.version"))"
}

init() {
    local wow="${1:?WOW_DIR (the folder with Data/)}"
    [ -d "$wow/Data" ] || die "no $wow/Data"
    [ ! -e "$V/.initialized" ] || die "already initialised ($V); move var/ aside for a new one"
    mdb_link
    mkdir -p "$V"/{run,logs,etc,data,honor}   # db/ only once the SQL is there: run() takes a db/ for a broken import
    chmod 700 "$V"
    rm -f "$RUN/error"
    if [ ! -f "$V/secrets.env" ]; then
        ( umask 077; printf 'ROOT_PASS=%s\nMANGOS_PASS=%s\n' "$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')" \
            "$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')" > "$V/secrets.env" )
    fi
    # 1. Server data from the player's own WoW files, while the database is set up (neither needs the other).
    local data_pid=
    if [ ! -f "$V/data/.complete" ]; then
        ( make_data "$wow" ) & data_pid=$!
    fi
    local t0=$SECONDS
    if [ -z "${WOWBG3_SQL_DIR:-}" ] && [ -f "$ROOT/dbpack/db.sha256" ]; then
        # 2. The database as the release carries it, ready made: unpacked, nothing imported (dbpack.py).
        say "unpacking the database"
        "$PY" "$ROOT/dbpack.py" unpack "$ROOT/dbpack" "$V/db" > "$V/logs/dbpack.log" 2>&1 \
            || fail "the database could not be unpacked (see var/logs/dbpack.log)"
        db_start
        "$MDB/bin/mariadb" --socket="$SOCK" -uroot -e "ALTER USER 'root'@'localhost' IDENTIFIED BY '$(secret ROOT_PASS)'; FLUSH PRIVILEGES;"
        cp "$ROOT/dbpack/sql.version" "$V/sql.version"
    else
        # 2. No ready-made database in this release: the SQL unpacked from the pack it carries (sqlpack/: vmangos'
        #    database, pinned in sql.lock), every file checked, and imported. No network.
        local S="${WOWBG3_SQL_DIR:-$V/sql}"
        if [ -z "${WOWBG3_SQL_DIR:-}" ] && [ ! -f "$S/.complete" ]; then
            say "unpacking the world database (fetch-sql.py, sqlpack)"
            progress "Unpacking the world database"
            "$PY" "$ROOT/fetch-sql.py" fetch "$S" --pack "${WOWBG3_SQL_PACK:-$ROOT/sqlpack}" --progress "$RUN/progress" --error "$RUN/error" \
                > "$V/logs/fetch-sql.log" 2>&1 || fail "$(cat "$RUN/error" 2>/dev/null || echo "the world database could not be unpacked (see var/logs/fetch-sql.log)")"
            say "$(tail -1 "$V/logs/fetch-sql.log")"
        fi
        [ -f "$S/world.sql" ] || fail "no world.sql in $S"
        # 3. Databases.
        say "creating the databases"
        progress "Creating the databases"
        install_db
        db_start
        "$MDB/bin/mariadb" --socket="$SOCK" -uroot -e "ALTER USER 'root'@'localhost' IDENTIFIED BY '$(secret ROOT_PASS)'; FLUSH PRIVILEGES;"
        import_sql sql "$S"
        # Which SQL the database holds (wowbg3-coord.py keys the mobs' abilities by it); the unpacked SQL (~200 MB)
        # goes: a new var/ makes it again from the pack.
        "$PY" "$ROOT/fetch-sql.py" version > "$V/sql.version"
        [ -n "${WOWBG3_SQL_DIR:-}" ] || rm -rf "$V/sql"
    fi
    sql -e "CREATE USER IF NOT EXISTS 'mangos'@'localhost' IDENTIFIED BY '$(secret MANGOS_PASS)';
            GRANT ALL ON mangos.* TO 'mangos'@'localhost'; GRANT ALL ON characters.* TO 'mangos'@'localhost';
            GRANT ALL ON realmd.* TO 'mangos'@'localhost'; GRANT ALL ON logs.* TO 'mangos'@'localhost'; FLUSH PRIVILEGES;"
    sql realmd -e "DELETE FROM realmlist; INSERT INTO realmlist (id, name, address, localAddress, localSubnetMask, port, icon, realmflags, timezone, allowedSecurityLevel, population, gamebuild_min, gamebuild_max, flag, realmbuilds) VALUES (1, 'WOW-BG3', '127.0.0.1', '127.0.0.1', '255.255.255.0', $WORLD_PORT, 0, 0, 2, 0, 0, 0, 0, 0, '');"
    say "databases ready in $((SECONDS - t0)) s"
    if [ -n "$data_pid" ]; then
        wait "$data_pid" || fail "the server's maps could not be made from the WoW files (see var/logs/extract-*.log)"
    fi
    # 3. Configs (the core's own dist files with our settings).
    local db="\".;0;mangos;$(secret MANGOS_PASS)"
    cp "$ROOT/etc/mangosd.conf.dist" "$V/etc/mangosd.conf"
    cp "$ROOT/etc/realmd.conf.dist" "$V/etc/realmd.conf"
    chmod 600 "$V/etc/mangosd.conf" "$V/etc/realmd.conf"
    set_conf "$V/etc/mangosd.conf" "DataDir=\"$V/data\"" "LogsDir=\"$V/logs\"" "HonorDir=\"$V/honor\"" \
        "LoginDatabase.Info=$db;realmd\"" "WorldDatabase.Info=$db;mangos\"" "CharacterDatabase.Info=$db;characters\"" \
        "LogsDatabase.Info=$db;logs\"" "BindIP=\"unix:$WORLD_SOCK\"" "WorldServerPort=$WORLD_PORT" "Console.Enable=1" \
        "Ra.Enable=0" "SOAP.Enabled=0" "PlayerLimit=5" "GM.LoginState=0" "GM.Visible=1" "GM.CheatGod=0" \
        "Warden.WinEnabled=0" "Warden.OSXEnabled=0" "PidFile=\"$RUN/mangosd-self.pid\""
    set_conf "$V/etc/realmd.conf" "LoginDatabaseInfo=$db;realmd\"" "BindIP=\"unix:$AUTH_SOCK\"" \
        "LogsDir=\"$V/logs\"" "PidFile=\"$RUN/realmd-self.pid\""
    db_stop
    rm -f "$RUN/progress"
    touch "$V/.initialized"
    say "initialised; start with: $0 start"
}

# A BG3 save's WoW character the database lacks (a new database, BG3's saves and their snapshots kept: a
# reinstall) is put back from its snapshot on its own account (wowsave.py rehome), here, before mangosd starts:
# mangosd reads its highest guids and its character names only when it starts. The release only (its tools sit
# beside server/, and the launcher gives the paths); a failure is logged and the server starts anyway.
rehome() {
    local t="$ROOT/../tools/link/tools/relenv.py"
    [ -f "$t" ] && [ -n "${WOWBG3_HOME:-}" ] && [ -n "${WOWBG3_DATA:-}" ] && [ -n "${WOWBG3_IO:-}" ] || return 0
    if ! WOWBG3_SERVER_VAR="$V" WOW_BG3_SERVER="$ROOT" "$PY" "$t" wowsave rehome; then
        say "the snapshots' characters were not all put back (the lines above say why)"
    fi
    return 0
}

# `run` owns its children: they stay in this script's process group, so one signal to the group reaches
# every one of them and nothing is left behind when the script is killed outright. mangosd and realmd both
# shut down cleanly on SIGTERM, and stop() still does the saveall. `start` (a server meant to outlive the
# command that started it) puts each child in its own session, as before.
OWN=0
start() {
    [ -e "$V/.initialized" ] || die "not initialised (init WOW_DIR first)"
    stale_pids
    db_start
    # The folders of var/ as it is now, at every start (a var/ moved since init, as the release's data folder moved
    # into Mods/WOW-BG3/data, keeps working; init writes the same).
    # The sockets too, so a server set up with TCP ports moves to them at its next start. No TCP_NODELAY: there is no
    # TCP (the core would log a failed option for every client).
    set_conf "$V/etc/mangosd.conf" "DataDir=\"$V/data\"" "LogsDir=\"$V/logs\"" "HonorDir=\"$V/honor\"" \
        "PidFile=\"$RUN/mangosd-self.pid\"" "BindIP=\"unix:$WORLD_SOCK\"" "Network.TcpNoDelay=0"
    set_conf "$V/etc/realmd.conf" "LogsDir=\"$V/logs\"" "PidFile=\"$RUN/realmd-self.pid\"" "BindIP=\"unix:$AUTH_SOCK\""
    # Where the coordinator finds them (benilla's WOW_BG3_WORLD_SOCKET and WOW_BG3_LOGON_SOCKET).
    printf 'WORLD_SOCKET=%s\nAUTH_SOCKET=%s\n' "$WORLD_SOCK" "$AUTH_SOCK" > "$V/sockets.env"
    # macOS has no setsid command: perl's POSIX::setsid, then exec (no spaces in the code: $sid is word-split).
    sid=setsid; [ "$MAC" = 1 ] && sid='perl -MPOSIX -e POSIX::setsid();exec(@ARGV)or(die)'
    if [ "$OWN" = 1 ]; then sid=""; fi   # `set -e`: a plain `&&` test that fails would end the script
    # `exec` in each background subshell, so the pid written here is the program's own: without it bash
    # keeps a wrapper shell in front of the program, the pid file names the wrapper, and stop() then finds
    # nothing to stop (a realmd that outlives the game keeps BG3's container, and Steam, busy).
    if ! alive realmd; then
        ( cd "$V" && exec $sid "$ROOT/bin/realmd" -c "$V/etc/realmd.conf" > "$V/logs/realmd.out" 2>&1 < /dev/null ) &
        echo $! > "$RUN/realmd.pid"
    fi
    if ! alive mangosd; then
        # No restart of the server's own: vmangos schedules one for its weekly PvP rank calculation
        # (AutoHonorRestart, on in the dist config), which came mid-session ("[SERVER] Restart in 15
        # Minutes"). Set at every start, so configs written before this get it too.
        # No reuse of item guids: a gap in today's table can be an item a BG3 save's snapshot brings back, and a
        # new item then had the guid of a restored one (wowsave.py keeps the highest above any snapshot).
        # A raid needs no raid group: a BG3 party is four at most and can never be one, so WoW's raids would be
        # shut for good. Level minimums, keys and attunements stay WoW's.
        set_conf "$V/etc/mangosd.conf" "AutoHonorRestart=0" "ReusableGuidPoolSize=0" "Instance.IgnoreRaid=1"
        rehome
        rm -f "$RUN/console"; mkfifo -m 600 "$RUN/console"
        # The console reads the fifo; a holder keeps it open so mangosd never sees end of input.
        ( exec $sid sleep $FOREVER > "$RUN/console" < /dev/null ) &
        echo $! > "$RUN/console-holder.pid"
        ( cd "$V" && exec $sid "$ROOT/bin/mangosd" -c "$V/etc/mangosd.conf" < "$RUN/console" > "$V/logs/mangosd.out" 2>&1 ) &
        echo $! > "$RUN/mangosd.pid"
    fi
    for _ in $(seq 1 240); do
        grep -q "World initialized" "$V/logs/mangosd.out" 2>/dev/null && { say "running: world $WORLD_SOCK, auth $AUTH_SOCK"; return 0; }
        alive mangosd || die "mangosd stopped (see var/logs/mangosd.out)"
        sleep 0.5
    done
    die "mangosd did not finish starting in 2 minutes"
}

# Every step of a stop holds whatever the daemons are doing meanwhile. A stop is often asked for by a signal that
# reached them too (BG3's whole process group, a session being ended), so one may be gone between the check and the
# signal meant for it, and a second signal may end a sleep here: with errexit on, either used to end the script in
# the middle of the stop (the pid files and the state "stopping" left, MariaDB never told to stop by us).
stop() {
    stale_pids
    if alive mangosd; then
        # Not for ever: with mangosd and the holder both just gone the pipe has no reader and the write would wait.
        within 3 bash -c 'echo saveall > "$1"' _ "$RUN/console" 2>/dev/null || true
        sleep 1 || true
        # A SIGTERM to the launcher's process group reaches mangosd too and it may be gone by now (its own clean
        # shutdown): a failed kill must not end stop() under `set -e`, or realmd and the state file stay behind.
        kill -INT "$(cat "$RUN/mangosd.pid")" 2>/dev/null || true
        # Its console thread waits in a read on the pipe: end of input lets it finish.
        alive console-holder && { kill "$(cat "$RUN/console-holder.pid")" 2>/dev/null || true; }
        for _ in $(seq 1 120); do alive mangosd || break; sleep 0.5 || true; done
        alive mangosd && { kill -9 "$(cat "$RUN/mangosd.pid")" 2>/dev/null || true; }
    fi
    alive console-holder && { kill "$(cat "$RUN/console-holder.pid")" 2>/dev/null || true; }
    alive realmd && { kill "$(cat "$RUN/realmd.pid")" 2>/dev/null || true; }
    for _ in $(seq 1 20); do            # a moment for the polite signals, so reap has nothing to do
        alive realmd || alive console-holder || break
        sleep 0.25 || true
    done
    db_stop
    reap
    rm -f "$RUN"/*.pid
    say "stopped"
}

# Nothing of ours may be left running: BG3 runs inside a container whose own init waits for every process
# in it, so one survivor keeps the game marked as running after the player has quit. Anything still alive
# after the clean stop above is killed here, and said in the log.
reap() {
    local p pid pgid
    for p in mangosd realmd console-holder mariadb; do
        alive "$p" || continue   # only the process we started (ours): a pid given since to something else is left alone
        pid=$(cat "$RUN/$p.pid")
        say "$p (pid $pid) did not stop: killing it"
        kill -9 "$pid" 2>/dev/null || true
    done
    # The last resort, and the one that needs no pid file to be right: anything else still in our own
    # process group. Only `run` has its children there (`start` leaves them a session of their own).
    # Read from /proc: the game's container has no `ps`. In /proc/PID/stat the process group is the
    # third field after the program name's closing bracket (the name itself may hold spaces).
    [ "$OWN" = 1 ] || return 0
    if [ "$MAC" = 1 ]; then   # no /proc: ps gives the process groups
        pgid=$(ps -o pgid= -p $$ | tr -d ' ')
        if [ "$pgid" != "$$" ]; then say "not a process group of our own ($pgid): no sweep"; return 0; fi
        # The list first, then the loop in this shell: a `ps | while` pipeline runs in our process group too, and
        # the sweep killed its own pipe (and with it this script, before "stopped").
        local procs; procs="$(ps -A -o pid=,pgid=)"
        while read -r pid g; do
            [ "$g" = "$pgid" ] && [ "$pid" != "$$" ] || continue
            kill -0 "$pid" 2>/dev/null || continue   # gone since the list (ps itself, a finished subshell)
            say "pid $pid is still in our process group: killing it"; kill -9 "$pid" 2>/dev/null || true
        done <<< "$procs"
        return 0
    fi
    pgid=$(sed 's/.*) //' /proc/self/stat 2>/dev/null | cut -d' ' -f3)
    [ -n "$pgid" ] || return 0
    # Only a group of our own: started without one (from another script), the group is the caller's.
    if [ "$pgid" != "$$" ]; then say "not a process group of our own ($pgid): no sweep"; return 0; fi
    for d in /proc/[0-9]*; do
        pid=${d#/proc/}
        [ "$pid" = "$$" ] && continue
        [ "$(sed 's/.*) //' "$d/stat" 2>/dev/null | cut -d' ' -f3)" = "$pgid" ] || continue
        say "pid $pid is still in our process group: killing it"
        kill -9 "$pid" 2>/dev/null || true
    done
    return 0
}

status() {
    for p in mariadb realmd mangosd; do
        if alive "$p"; then echo "$p running (pid $(cat "$RUN/$p.pid"))"; else echo "$p stopped"; fi
    done
}

console() {
    alive mangosd || die "mangosd is not running"
    local log="$V/logs/mangosd.out" before; before=$(wc -c < "$log")
    printf '%s\n' "$1" > "$RUN/console"
    # The reply comes in one server tick: done once this command's own reply line is there (WOWBG3 and its
    # verb: `wowbg3 vendor ...` answers `WOWBG3 vendor ...`, `wowbg3 HERO VERB ...` `WOWBG3 VERB ...`) and
    # the log has been still for 0.15 s; the wait ($2, default 2 s) is only the most. A fixed sleep cost
    # every inventory call 3 s, so loot and a vendor's wares took seconds to reach BG3 (a playtest report).
    # `wowbg3 HERO bot list` answers `WOWBG3 bots ...` (the plural): looked for as "WOWBG3 bot " it was never found
    # and every such call waited its whole time, 3 s on each load. `account create` answers "Account created: NAME";
    # anything else waits the whole time as before.
    local w0 w1 w2 want=""
    read -r w0 w1 w2 _ <<< "$1"
    if [ "$w0" = wowbg3 ]; then
        case "$w1" in inv|loot|vendor) want="WOWBG3 $w1 ";; *) want="WOWBG3 ${w2}s\?\( \|$\)";; esac
    elif [ "$w0" = account ] && [ "$w1" = create ]; then
        want="Account created: "
    fi
    local most=$(( ${2:-2} * 20 )) ticks=0 still=0 size=$before now
    while [ "$ticks" -lt "$most" ]; do
        sleep 0.05
        ticks=$((ticks + 1))
        now=$(wc -c < "$log")
        if [ "$now" -ne "$size" ]; then size=$now; still=0; else still=$((still + 1)); fi
        if [ -n "$want" ] && [ "$still" -ge 3 ] && [ "$now" -gt "$before" ] && tail -c +"$((before + 1))" "$log" | grep -q "$want"; then
            break
        fi
    done
    tail -c +"$((before + 1))" "$log" | tr -d '\r' | sed 's/\x1b\[[0-9;]*m//g' | grep -v '^$\|^mangos>$' || true
}

mmtile() {
    local map="$1" x="$2" y="$3" win="${4:-}"
    local f; f=$(printf '%s/data/mmaps/%03d%02d%02d.mmtile' "$V" "$map" "$y" "$x")
    local part="${f%.mmtile}.part.mmtile" T="$ROOT/bin/Extractors" swap=""
    [ -f "$part" ] && swap=" reload"   # the server may hold the part: the whole tile replaces it
    if [ ! -f "$f" ]; then
        # WOWBG3_MMTILE_LOW=1: a whole tile built behind its part, on a spare core below the game (nice 10)
        local low=(); [ "${WOWBG3_MMTILE_LOW:-}" = 1 ] && command -v nice >/dev/null && low=(nice -n 10)
        ( cd "$V/data" && ${low[@]+"${low[@]}"} "$T/MoveMapGenerator" "$map" --tile "$x,$y" ${win:+--window "$win"} --silent --threads 1 \
            --configInputPath "$T/config.json" --offMeshInput "$T/offmesh.txt" >> "$V/logs/mmaps.log" 2>&1 ) || true
    fi
    if [ -n "$win" ] && [ ! -f "$f" ]; then
        [ -f "$part" ] || { say "no tile part $map $x $y $win (nothing walkable there?)"; return 0; }
        swap=" reload"   # a wider part replaces a narrower one
    fi
    [ -f "$f" ] || [ -n "$win" ] || { say "no tile $map $x $y (nothing walkable there?)"; return 0; }
    alive mangosd && console "wowbg3 - mmtile $map $x $y$swap" 1 | grep "WOWBG3 mmtile" || true
}

# The release's foreground mode (launcher.conf [server]). A var/ whose init never finished (BG3 closed
# during the first start) is made again: what of it was finished and checked (the built data, the
# passwords) is kept, the rest removed, as is any var/.incomplete-* an older version left.
state() { mkdir -p "$RUN"; echo "$1" > "$RUN/state.tmp" && mv -f "$RUN/state.tmp" "$RUN/state"; }
run() {
    local wow="${1:?WOW_DIR (the folder with Data/)}" quit=0
    trap 'quit=1' TERM INT
    for old in "$V".incomplete-*; do
        [ -d "$old" ] || continue
        say "removing $old (an unfinished first start an older version kept)"
        rm -rf -- "$old"
    done
    if [ ! -e "$V/.initialized" ]; then
        if [ -d "$V/db" ]; then
            local aside="$V.incomplete-$(date +%Y%m%d-%H%M%S)"
            say "an unfinished first start in $V: moved to $aside"
            mv "$V" "$aside"
            mkdir -p "$V"; [ -d "$aside/data" ] && [ -f "$aside/data/.complete" ] && mv "$aside/data" "$V/data"
            [ -f "$aside/secrets.env" ] && mv "$aside/secrets.env" "$V/secrets.env"
            rm -rf -- "$aside"
        fi
        state init
        ( trap - TERM INT; init "$wow" ) & local ip=$!
        while kill -0 "$ip" 2>/dev/null; do
            [ "$quit" = 1 ] && { say "stopped during the first start"; kill "$ip" 2>/dev/null; wait "$ip" || true; db_stop || true; state stopped; exit 0; }
            sleep 0.5 || true   # a SIGTERM to the process group ends the sleep (set -e must not end us)
        done
        wait "$ip" || { [ -s "$RUN/error" ] || echo "the first start failed (see $V/logs)" > "$RUN/error"
                        state failed; die "first start failed: $(cat "$RUN/error")"; }
    fi
    state starting
    OWN=1
    start || { state failed; stop || true; exit 1; }
    state running
    while [ "$quit" = 0 ]; do
        for p in mariadb realmd mangosd; do
            alive "$p" && continue
            [ "$quit" = 1 ] && break   # we are being stopped: the signal that told us reached the daemons too
            say "$p stopped by itself"; state failed; stop || true; exit 1
        done
        # BG3 gone (the launcher plugin's WOWBG3_BG3_PID): macOS has no parent-death signal, so a BG3 that crashed
        # sends no SIGTERM; stop as if it had (on Linux the signal comes first and this never fires).
        if [ -n "${WOWBG3_BG3_PID:-}" ] && ! kill -0 "$WOWBG3_BG3_PID" 2>/dev/null; then
            say "BG3 (pid $WOWBG3_BG3_PID) is gone: stopping"; break
        fi
        sleep 1 || true   # a SIGTERM to the process group ends the sleep (set -e must not end us)
    done
    state stopping
    # From here a further signal changes nothing: the launcher sends its own at BG3's exit after the one that began
    # this stop, and a session that is being ended signals every process at once (stop() says what that used to do).
    trap '' TERM INT
    stop
    state stopped
    exit 0
}

case "${1:-}" in
    init) init "${2:-}";;
    dbpack) dbpack "${2:-}";;
    run) run "${2:-}";;
    start) start;;
    stop) stop;;
    status) status;;
    account)
        [ -n "${3:-}" ] || die "account NAME PASS [GMLEVEL]"
        console "account create $2 $3" 2 | grep -v "$3" || true
        [ -z "${4:-}" ] || console "account set gmlevel $2 $4" 1;;
    console) console "${2:?command}" "${3:-2}";;
    mmtile) mmtile "${2:?MAP}" "${3:?X}" "${4:?Y}" "${5:-}";;
    mmtiles)
        r="${5:-1}"
        for dx in $(seq -"$r" "$r"); do for dy in $(seq -"$r" "$r"); do mmtile "$2" $(( $3 + dx )) $(( $4 + dy )); done; done;;
    *) sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'; exit 2;;
esac
