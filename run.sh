#!/bin/bash
# run.sh - menu and helper commands for the Parallel Web Scraper.
# Run "./run.sh" for the menu or "./run.sh help" for the commands.

cd "$(dirname "$0")" || exit 1

URL_FILE="urls.txt"
DEMO_PORT=8099

# ---------- functions ----------

setup() {
    echo "Installing gcc, make and curl (asks for your password)..."
    sudo apt-get update && sudo apt-get install -y build-essential curl
}

check_tools() {
    local tools=(gcc make curl)
    local missing=()
    for tool in "${tools[@]}"; do
        command -v "$tool" > /dev/null || missing+=("$tool")
    done
    if [ ${#missing[@]} -gt 0 ]; then
        echo "Missing: ${missing[*]}. Run this first:  ./run.sh setup"
        return 1
    fi
}

build() {
    check_tools && make
}

check_network() {
    if ping -c 1 -W 2 example.com > /dev/null 2>&1 ||
       curl -s -m 5 -o /dev/null http://example.com; then
        echo "Network: OK"
    else
        echo "Network: no internet. Downloads will fail; './run.sh demo' works offline."
    fi
}

start() {
    build || return 1
    check_network
    ./bin/scraper "$@"
}

ask_and_start() {
    read -rp "How many downloads at the same time? [4] " n
    read -rp "Speed limit, e.g. 50K (empty = no limit): " rate
    local options=(-f "$URL_FILE" -n "${n:-4}")
    if [ -n "$rate" ]; then
        options+=(-r "$rate")
    fi
    start "${options[@]}"
}

show_urls() {
    local urls
    mapfile -t urls < <(grep -vE '^[[:space:]]*(#|$)' "$URL_FILE")
    echo "${#urls[@]} URLs in $URL_FILE:"
    for i in "${!urls[@]}"; do
        echo "  $((i + 1)). ${urls[$i]}"
    done
}

add_url() {
    local url="$1"
    if [ -z "$url" ]; then
        read -rp "URL: " url
    fi
    case "$url" in
        http://*|https://*) echo "$url" >> "$URL_FILE"; echo "Added." ;;
        *) echo "A URL must start with http:// or https://"; return 1 ;;
    esac
}

# Pull the title and the links out of every downloaded page.
analyze() {
    shopt -s nullglob
    local pages=(downloads/*.htm*)
    shopt -u nullglob
    if [ ${#pages[@]} -eq 0 ]; then
        echo "No pages yet. Start a download first."
        return 1
    fi
    mkdir -p reports
    : > reports/all_links.tmp
    {
        printf "%-40s %6s  %s\n" "Page" "Links" "Title"
        for page in "${pages[@]}"; do
            title=$(tr '\n' ' ' < "$page" | grep -aoiE '<title[^>]*>[^<]*' |
                    head -n 1 | sed 's/^<[^>]*>[[:space:]]*//')
            links=$(grep -aoE 'href="https?://[^"]+"' "$page" |
                    cut -d'"' -f2 | sort -u)
            count=0
            if [ -n "$links" ]; then
                count=$(echo "$links" | wc -l)
                echo "$links" >> reports/all_links.tmp
            fi
            name=$(basename "$page")
            printf "%-40.40s %6d  %s\n" "$name" "$count" "${title:-(no title)}"
        done
    } > reports/titles.txt
    sort -u reports/all_links.tmp > reports/links.txt
    rm -f reports/all_links.tmp
    cat reports/titles.txt
    echo
    echo "Unique links: $(wc -l < reports/links.txt)  (reports/links.txt)"
}

show_processes() {
    local master
    master=$(pgrep -xo scraper)
    if [ -z "$master" ]; then
        echo "The scraper is not running."
        return 1
    fi
    ps -o pid,ppid,ni,stat,etime,args -p "$master" --ppid "$master" | cut -c1-110
}

# Offline demonstration: a small web server on this machine.
demo() {
    build || return 1
    if ! command -v python3 > /dev/null; then
        echo "The demo needs python3."
        return 1
    fi
    mkdir -p demo_site
    local sizes=(1 2 3 4 5)
    for mb in "${sizes[@]}"; do
        [ -f "demo_site/file$mb.bin" ] ||
            dd if=/dev/zero of="demo_site/file$mb.bin" bs=1M count="$mb" status=none
    done
    echo '<html><title>Demo page</title><a href="http://example.com">x</a></html>' \
        > demo_site/page.html

    python3 -m http.server "$DEMO_PORT" --bind 127.0.0.1 \
        --directory demo_site > /dev/null 2>&1 &
    local server=$!
    trap 'kill $server 2> /dev/null' EXIT
    trap : INT                      # Ctrl+C stops the scraper, not this script
    sleep 1

    local base="http://127.0.0.1:$DEMO_PORT"
    {
        echo "$base/page.html"
        for mb in "${sizes[@]}"; do echo "$base/file$mb.bin"; done
        echo "$base/missing.html"
        echo "http://127.0.0.1:1/refused"
    } > demo_site/urls.txt

    ./bin/scraper -f demo_site/urls.txt -n 3 -r 400K "$@"
    local result=$?
    trap - INT EXIT
    kill "$server" 2> /dev/null
    return $result
}

clean() {
    rm -rf bin downloads logs reports demo_site
    echo "Removed bin, downloads, logs, reports and demo_site."
}

help() {
    cat << EOF
./run.sh                 menu
./run.sh setup           install gcc, make and curl
./run.sh start [opts]    download everything in $URL_FILE
                         -n 4 parallel, -r 200K speed limit, -t 60 timeout, -p 10 nice
./run.sh demo            offline demonstration with a local server
./run.sh monitor         live view from a second terminal
./run.sh pause N         pause download N (also: resume N, cancel N; N can be all)
./run.sh ps              show the master and child processes
./run.sh urls            list the URLs
./run.sh add URL         add a URL
./run.sh analyze         titles and links of the downloaded pages
./run.sh summary         summary of the last run
./run.sh clean           delete everything that was generated
EOF
}

summary() {
    if [ -f logs/summary.txt ]; then
        cat logs/summary.txt
    else
        echo "No run yet."
    fi
}

menu() {
    local items=("Start downloading" "Show URLs" "Add a URL"
                 "Offline demo" "Analyze pages (titles, links)"
                 "Last summary" "Clean" "Exit")
    while true; do
        echo
        echo "===== Parallel Web Scraper ====="
        for i in "${!items[@]}"; do
            echo "  $((i + 1))) ${items[$i]}"
        done
        read -rp "Choose: " choice || break
        echo
        case "$choice" in
            1) ask_and_start ;;
            2) show_urls ;;
            3) add_url ;;
            4) demo ;;
            5) analyze ;;
            6) summary ;;
            7) clean ;;
            8) break ;;
            *) echo "Enter a number from 1 to ${#items[@]}." ;;
        esac
    done
}

# ---------- main ----------

command="${1:-menu}"
[ $# -gt 0 ] && shift

case "$command" in
    menu)    menu ;;
    setup)   setup ;;
    build)   build ;;
    start)   start "$@" ;;
    demo)    demo "$@" ;;
    monitor) ./bin/monitor "$@" ;;
    pause|resume|cancel) ./bin/monitor "$command" "${1:-all}" ;;
    ps)      show_processes ;;
    urls)    show_urls ;;
    add)     add_url "$1" ;;
    analyze) analyze ;;
    summary) summary ;;
    clean)   clean ;;
    help|-h|--help) help ;;
    *) echo "Unknown command: $command"; help; exit 2 ;;
esac
