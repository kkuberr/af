#!/usr/bin/env bash
# Запуск с локальной консоли. Изменения настроек только в профиле tune.
set -eu
export LC_ALL=C
cd -- "$(dirname -- "$0")"
usage() {
    echo 'sudo bash lab.sh НОМЕР ИНТЕРФЕЙС [СЕКУНДЫ] [ПРОГОН] [base|tune] [параметры]'
    echo 'sudo bash lab.sh 2 enp3s0 5 401 base --diagnose'
    echo 'sudo bash lab.sh 1 enp3s0 600 402 tune --cpu 2'
    echo 'bash lab.sh check enp3s0'
    echo 'bash lab.sh build'
}
fail() { echo "$*" >&2; exit 1; }
if [[ ${1:-} == build ]]; then
    g++ -std=c++17 -O3 -march=native -Wall -Wextra main.cpp -o ring-local.tmp
    mv -f ring-local.tmp ring-local
    echo 'Готов ring-local. Скрипт будет запускать его.'
    exit 0
fi
if (( $# < 2 )); then usage; exit 1; fi
id=$1; iface=$2; shift 2
[[ $iface =~ ^[[:alnum:]_][[:alnum:]_.-]*$ && -d /sys/class/net/$iface ]] || fail 'Проверь имя карты через ip -br link'
dev=/sys/class/net/$iface
read_value() { cat "$1" 2>/dev/null || echo '?'; }
speed=$(read_value "$dev/speed")
duplex=$(read_value "$dev/duplex")
link=$(read_value "$dev/carrier")
queues=("$dev"/queues/rx-*)
snapshot() {
    echo "Linux $(uname -rm), $iface, speed=$speed Mb/s, duplex=$duplex, carrier=$link, RX=${#queues[@]}"
    if command -v ethtool >/dev/null; then
        ethtool -i "$iface" || :
        ethtool -c "$iface" || :
        ethtool --show-eee "$iface" || :
    else echo 'ethtool отсутствует. Обмен доступен, настройка карты пропускается.'; fi
    grep -F "$iface" /proc/interrupts || :
    for n in rx_errors rx_dropped tx_errors tx_dropped; do echo "$n=$(read_value "$dev/statistics/$n")"; done
}
if [[ $id == check ]]; then snapshot; exit 0; fi
(( EUID==0 )) || fail 'Запусти через sudo bash lab.sh ...'
[[ $id =~ ^([1-9]|10)$ ]] || fail 'Номер узла 1..10'
seconds=${1:-600}; run=${2:-1}; profile=${3:-base}
if (( $# >= 3 )); then shift 3; else shift "$#"; fi
[[ $seconds =~ ^[1-9][0-9]{0,3}$ && $seconds -le 3600 ]] || fail 'Время от 1 до 3600 секунд'
[[ $run =~ ^[1-9][0-9]{0,8}$ ]] || fail 'Номер прогона от 1 до 999999999'
[[ $profile == base || $profile == tune ]] || fail 'Профиль base или tune'
[[ $link != 0 ]] || fail 'Нет соединения. Проверь кабель и состояние интерфейса.'
if [[ $speed =~ ^[0-9]+$ && $speed -lt 1000 ]]; then echo "Внимание, всего $speed Мбит/с. Для 3 узлов и 1024 байт 200 мкс недостижимы."; fi
if (( ${#queues[@]} > 1 )); then echo 'Несколько очередей RX. При тайм-ауте READY проверь выбор очереди в инструкции.'; fi
cpu=; mode=auto; xdp=native; extra=()
while (( $# )); do
    case $1 in
        --cpu) cpu=${2:?}; shift 2;;
        --mode) mode=${2:?}; shift 2;;
        --xdp) xdp=${2:?}; shift 2;;
        --diagnose|--no-mlock) extra+=("$1"); shift;;
        --queue|--nodes|--bytes|--startup-sec|--timeout-ms|--max-cycles)
            extra+=("$1" "${2:?}"); shift 2;;
        *) fail "Неизвестный параметр $1";;
    esac
done
# Выбираем первое доступное физическое ядро вне CPU 0 и его SMT-соседей.
# Если есть явно изолированное ядро, предпочитаем его.
in_list() {
    local item lo hi
    local IFS=,
    for item in $2; do
        lo=${item%-*}; hi=${item#*-}
        if (( $1 >= lo && $1 <= hi )); then return 0; fi
    done
    return 1
}
if [[ -z $cpu ]]; then
    allowed=$(awk '/^Cpus_allowed_list:/{print $2}' /proc/self/status)
    root=/sys/devices/system/cpu
    siblings=$(cat "$root/cpu0/topology/thread_siblings_list" 2>/dev/null || echo 0)
    isolated=$(cat "$root/isolated" 2>/dev/null || true)
    best=-1
    for d in "$root"/cpu[0-9]*; do
        n=${d##*cpu}
        in_list "$n" "$allowed" || continue
        score=0
        if ! in_list "$n" "$siblings"; then score=2; fi
        if in_list "$n" "$isolated"; then score=$((score+4)); fi
        if (( score>best )); then best=$score; cpu=$n; fi
    done
fi
[[ $cpu =~ ^[0-9]+$ ]] || fail 'Укажи --cpu вручную'
exe=./ring-local
if [[ ! -x $exe ]]; then
    [[ $(uname -m) == x86_64 ]] || fail 'Для этого процессора выполни bash lab.sh build'
    exe=./ring-amd64
    [[ -x $exe ]] || fail 'Скопируй папку на диск и выполни chmod +x ring-amd64'
fi
out="results/run-${run}-node-${id}"
mkdir -p results
mkdir "$out" || fail 'Этот номер уже занят. Укажи новый номер прогона на всех ПК.'
echo "$iface, CPU $cpu, $seconds с, $profile, $out"
snapshot > "$out/before.txt" 2>&1
gov=/sys/devices/system/cpu/cpu$cpu/cpufreq/scaling_governor
oldgov=; oldrx=; oldadaptive=; change_gov=0; change_rx=0; change_ad=0
child=
restore() {
    local status=$? failed=0
    trap - EXIT INT TERM HUP
    set +e
    if [[ -n $child ]]; then kill -TERM "$child" 2>/dev/null; wait "$child"; fi
    if (( change_rx )); then ethtool -C "$iface" rx-usecs "$oldrx" || failed=1; fi
    if (( change_ad )); then ethtool -C "$iface" adaptive-rx "$oldadaptive" || failed=1; fi
    if (( change_gov )); then echo "$oldgov" > "$gov" || failed=1; fi
    snapshot > "$out/after.txt" 2>&1
    if (( failed )); then echo "Проверь восстановление по $out/original.txt" >&2; status=1; fi
    if [[ ${SUDO_UID:-} =~ ^[0-9]+$ && ${SUDO_GID:-} =~ ^[0-9]+$ ]]; then
        chown "$SUDO_UID:$SUDO_GID" "$out" "$out"/* 2>/dev/null
    fi
    echo "Результаты в $out"
    exit "$status"
}
trap restore EXIT
trap 'exit 130' INT TERM HUP
if [[ $profile == tune ]]; then
    oldgov=$(read_value "$gov")
    oldrx=$(awk '$1=="rx-usecs:" {print $2; exit}' "$out/before.txt")
    oldadaptive=$(awk '$1=="Adaptive" && $2=="RX:" {print $3; exit}' "$out/before.txt")
    printf 'interface=%s\ncpu=%s\ngovernor=%s\nrx-usecs=%s\nadaptive-rx=%s\n' "$iface" "$cpu" "$oldgov" "$oldrx" "$oldadaptive" > "$out/original.txt"
    if [[ -w $gov && $oldgov =~ ^[a-zA-Z0-9_-]+$ && $oldgov != performance ]]; then
        change_gov=1
        if ! echo performance > "$gov"; then change_gov=0; echo 'CPU оставлен как есть'; fi
    fi
    if [[ $oldadaptive == on && $oldrx =~ ^[0-9]+$ ]]; then
        change_ad=1
        if ! ethtool -C "$iface" adaptive-rx off; then change_ad=0; fi
    fi
    if [[ $oldrx =~ ^[0-9]+$ && ( $oldrx != 0 || $change_ad == 1 ) && ( $oldadaptive == off || $change_ad == 1 ) ]]; then
        change_rx=1
        if ! ethtool -C "$iface" rx-usecs 0; then echo 'Карта не приняла rx-usecs 0'; fi
    fi
    echo "Применённые изменения CPU=$change_gov adaptive-rx=$change_ad запрос_rx-usecs=$change_rx"
    echo "governor=$(read_value "$gov")" > "$out/active.txt"
    snapshot >> "$out/active.txt" 2>&1
fi
# Для коротких проверок не резервируем весь десятиминутный массив.
capacity=32000000
if (( seconds<500 )); then capacity=$((seconds*64000+100000)); fi
if (( seconds>600 )); then capacity=$((seconds*45000+5000000)); if (( capacity>100000000 )); then capacity=100000000; fi; fi
"$exe" --id "$id" --interface "$iface" --cpu "$cpu" --duration-sec "$seconds" --run "$run" \
    --mode "$mode" --xdp "$xdp" --max-cycles "$capacity" --out "$out/cycles.csv" "${extra[@]}" &
child=$!
rc=0
wait "$child" || rc=$?
child=
exit "$rc"
