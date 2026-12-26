#!/usr/bin/env bash
# Linux, Bash 4.4+. Работа с локальной консоли; IP для AF_XDP не нужен.
set -Eeuo pipefail
export LC_ALL=C
umask 077
SELF=$(readlink -f -- "${BASH_SOURCE[0]}")
HERE=${SELF%/*}
CG=/sys/fs/cgroup
SYS_CPU=/sys/devices/system/cpu
SYS_NET=/sys/class/net
PROC=/proc
RUN_ROOT=/run/ring-lab

say() {
    printf '%s\n' "$*"
    if [[ -n ${tuning_log:-} ]]; then printf '%s\n' "$*" >> "$tuning_log"; fi
}
die() { say "ОШИБКА: $*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }
read_value() { cat -- "$1" 2>/dev/null || true; }
usage() {
    cat <<'HELP'
sudo bash start.sh                          вопросы на экране и запуск
sudo bash start.sh 2 enp3s0 600 501          узел, карта, секунды, номер опыта
sudo bash start.sh 2 enp3s0 60 502 --profile base
sudo bash start.sh check [enp3s0]            только сбор сведений
sudo bash start.sh restore                  восстановление после аварии
bash start.sh build                         сборка C++ на этом ПК

Параметры: --profile tune|base, --cpu N, --irq-cpu N, --queue N,
           --nodes 2..10, --bytes 1..1460, --startup-sec 1..3600,
           --mode auto|zero|copy, --xdp native|skb, --diagnose,
           --rt 0..98, --max-cycles N.
           --no-isolation | --require-isolation, --no-diagnose
Диагностика включена. В tune скрипт пробует изолировать физическое ядро.
По умолчанию: tune, 3 узла, 1024 байта, очередь 0, ожидание старта 600 с.
IP не нужен. ПК подключаются к одному отдельному лабораторному коммутатору.
Номер опыта и время одинаковы на всех ПК. Порядок запуска: 2, 3, 1.
HELP
}
number_between() {
    [[ $1 =~ ^(0|[1-9][0-9]{0,8})$ ]] && (( $1 >= $2 && $1 <= $3 ));
}
in_list() {
    local item lo hi; local IFS=,
    for item in $2; do
        lo=${item%-*}; hi=${item#*-}
        [[ $lo =~ ^[0-9]+$ && $hi =~ ^[0-9]+$ ]] || continue
        if (( $1 >= lo && $1 <= hi )); then return 0; fi
    done
    return 1
}
pid_token() {
    # Поле starttime защищает от повторного использования PID. Имя в () с пробелами.
    local line
    line=$(read_value "$PROC/$1/stat"); [[ -n $line ]] || return 1
    line=${line##*) }; awk '$1 !~ /^[ZX]$/ {print $20}' <<< "$line"
}
same_process() { [[ -n $2 && $(pid_token "$1") == "$2" ]]; }
check_iface() {
    [[ $1 =~ ^[a-zA-Z0-9_][a-zA-Z0-9_.-]{0,14}$ && -d $SYS_NET/$1 ]] ||
        die "Нет интерфейса $1. Посмотри ip -br link."
    [[ $(read_value "$SYS_NET/$1/type") == 1 && ! -d $SYS_NET/$1/wireless ]] ||
        die 'Нужна проводная Ethernet-карта.'
    [[ ! -e $SYS_NET/$1/master ]] || die 'Карта входит в мост/bond. Выбери отдельную карту.'
}
select_iface() {
    local path name n=0 answer
    local cards=()
    ip -br link
    for path in "$SYS_NET"/*; do
        name=${path##*/}
        [[ $name != lo && -e $path/device && ! -d $path/wireless &&
           ! -e $path/master && $(read_value "$path/type") == 1 ]] || continue
        cards+=("$name"); n=$((n+1))
        say "$n) $name  MAC=$(read_value "$path/address")  кабель=$(read_value "$path/carrier")"
    done
    (( n )) || die 'Не нашёл физическую проводную карту. Укажи её имя в команде запуска.'
    read -r -p 'Номер карты, подключённой к лабораторному коммутатору: ' answer
    number_between "$answer" 1 "$n" || die 'Неверный номер карты.'
    iface=${cards[answer-1]}
}
choose_cpus() {
    local path n score best=-999 allowed siblings isolated numa local_cpus=''
    allowed=$(awk '/^Cpus_allowed_list:/{print $2}' "$PROC/self/status")
    siblings=$(read_value "$SYS_CPU/cpu0/topology/thread_siblings_list")
    isolated=$(read_value "$SYS_CPU/isolated")
    numa=$(read_value "$SYS_NET/$iface/device/numa_node")
    if [[ $numa =~ ^[0-9]+$ ]]; then
        local_cpus=$(read_value "/sys/devices/system/node/node$numa/cpulist")
    fi
    if [[ -z $cpu ]]; then
        for path in "$SYS_CPU"/cpu[0-9]*; do
            n=${path##*cpu}; in_list "$n" "$allowed" || continue
            score=0
            if ! in_list "$n" "$siblings"; then score=$((score+4)); fi
            if in_list "$n" "$local_cpus"; then score=$((score+2)); fi
            if in_list "$n" "$isolated"; then score=$((score+8)); fi
            if (( score > best )); then best=$score; cpu=$n; fi
        done
    fi
    number_between "$cpu" 0 1023 && in_list "$cpu" "$allowed" || die 'Выбранный CPU недоступен.'
    siblings=$(read_value "$SYS_CPU/cpu$cpu/topology/thread_siblings_list")
    if [[ -z $irq_cpu ]]; then
        best=-999
        for path in "$SYS_CPU"/cpu[0-9]*; do
            n=${path##*cpu}; in_list "$n" "$allowed" || continue
            score=0
            if ! in_list "$n" "$siblings"; then score=$((score+8)); fi
            if in_list "$n" "$local_cpus"; then score=$((score+2)); fi
            if (( n == 0 )); then score=$((score+1)); fi
            if (( score > best )); then best=$score; irq_cpu=$n; fi
        done
    fi
    number_between "$irq_cpu" 0 1023 && in_list "$irq_cpu" "$allowed" || die 'CPU для сети недоступен.'
}
snapshot() {
    local arg path
    date -u '+%Y-%m-%dT%H:%M:%SZ'; uname -a
    cat /etc/os-release 2>/dev/null || true
    say '=== CPU / память / диск ==='
    lscpu 2>/dev/null || true
    cat "$PROC/meminfo"; df -h "$HERE"
    ps -eo pid,psr,ni,comm --sort=psr 2>/dev/null || true
    say '=== Сеть ==='
    ip -details link show dev "$iface"
    ip -br address; ip route show
    for arg in speed duplex carrier mtu ifindex operstate; do
        say "$arg=$(read_value "$SYS_NET/$iface/$arg")"
    done
    if have ethtool; then
        for arg in '' -i -c --show-eee -l -k -n -x -S; do
            say "=== ethtool $arg $iface ==="
            if [[ -n $arg ]]; then ethtool "$arg" "$iface" || true
            else ethtool "$iface" || true; fi
        done
    else say 'ethtool отсутствует; настройки карты будут пропущены.'; fi
    say '=== IRQ ==='; cat "$PROC/interrupts"
    say '=== Частота / RPS / XPS ==='
    for path in "$SYS_CPU"/cpufreq/policy*/scaling_governor \
        "$SYS_CPU"/cpufreq/policy*/energy_performance_preference \
        "$SYS_NET/$iface"/queues/rx-*/rps_cpus "$SYS_NET/$iface"/queues/tx-*/xps_cpus; do
        [[ -f $path ]] && say "$path=$(read_value "$path")"
    done
    for path in "$SYS_NET/$iface/device/msi_irqs/"[0-9]*; do
        [[ -e $path ]] || continue
        arg=${path##*/}
        say "IRQ $arg: allowed=$(read_value "$PROC/irq/$arg/smp_affinity_list") effective=$(read_value "$PROC/irq/$arg/effective_affinity_list")"
    done
    if have systemctl; then systemctl is-active irqbalance.service || true; fi
    return 0
}
# Журнал записывается ДО попытки изменения. Даже частичный отказ требует отката.
record() { printf '%s\t%s\t%s\n' "$1" "$2" "$3" >> "$state/journal"; }
write_sys() { printf '%s\n' "$2" > "$1"; }
tune_sys() {
    local path=$1 target=$2 old
    [[ -f $path && -w $path ]] || return 0
    old=$(read_value "$path"); [[ -n $old && $old != "$target" ]] || return 0
    record sys "$path" "$old"
    if write_sys "$path" "$target"; then say "SET $path = $(read_value "$path")"
    else say "SKIP $path (ядро отказало)"; fi
}
# Временная группа верхнего уровня. Посторонние процессы в неё не переносим.
release_partition() {
    local group=$CG/ring-${state##*/}
    if [[ -d $group ]]; then
        if [[ -f $group/cpuset.cpus.partition && $(read_value "$group/cpuset.cpus.partition") != member ]]; then
            write_sys "$group/cpuset.cpus.partition" member || return 1
        fi
        rmdir "$group" || return 1
    fi
    if [[ -f $state/enabled-cpuset ]] && grep -qw cpuset "$CG/cgroup.subtree_control"; then
        # Не отключаем контроллер, если его начала использовать другая группа.
        local file
        for file in "$CG"/*/cgroup.subtree_control; do
            if grep -qw cpuset "$file" 2>/dev/null; then return 1; fi
        done
        write_sys "$CG/cgroup.subtree_control" -cpuset || return 1
        if grep -qw cpuset "$CG/cgroup.subtree_control"; then return 1; fi
    fi
    rm -f "$state/enabled-cpuset"
    return 0
}
reserve_partition() {
    local group=$CG/ring-${state##*/} list allowed n path
    list=$(read_value "$SYS_CPU/cpu$cpu/topology/thread_siblings_list")
    allowed=$(awk '/^Cpus_allowed_list:/{print $2}' "$PROC/self/status")
    in_list "$cpu" "$list" || return 1
    if in_list "$irq_cpu" "$list" || in_list 0 "$list"; then return 1; fi
    [[ -w $CG/cgroup.subtree_control && ! -e $group ]] || return 1
    grep -qw cpuset "$CG/cgroup.controllers" || return 1
    for path in "$SYS_CPU"/cpu[0-9]*; do
        n=${path##*cpu}
        if in_list "$n" "$list"; then
            in_list "$n" "$allowed" || return 1
            in_list "$n" "$(read_value "$CG/cpuset.cpus.effective")" || return 1
        fi
    done
    record partition - - || die 'Ошибка записи журнала'
    if ! grep -qw cpuset "$CG/cgroup.subtree_control"; then
        touch "$state/enabled-cpuset" || return 1
        write_sys "$CG/cgroup.subtree_control" +cpuset || return 1
    fi
    mkdir "$group" || return 1
    [[ -w $group/cpuset.cpus.partition ]] || return 1
    write_sys "$group/cpuset.cpus" "$list" || return 1
    write_sys "$group/cpuset.cpus.partition" isolated || return 1
    [[ $(read_value "$group/cpuset.cpus.partition") == isolated &&
       $(read_value "$group/cpuset.cpus.effective") == "$list" ]] || return 1
    write_sys "$group/cgroup.procs" "$child" || return 1
    grep -qx "$child" "$group/cgroup.procs" || die 'Не удалось подтвердить PID в группе'
    [[ $(read_value "$group/cpuset.cpus.partition") == isolated ]] || die 'Ядро потеряло изоляцию'
    say "ISOLATED CPU $list, PID $child"
    printf 'isolation=isolated\nisolated_cpus=%s\n' "$list" >> "$out/launch.txt" || die 'Ошибка записи отчёта'
}
restore_one() {
    local kind=$1 key=$2 old=$3 current
    case $kind in
        partition) release_partition;;
        sys)
            [[ $(read_value "$key") != "$old" ]] || return 0
            write_sys "$key" "$old" || return 1
            current=$(read_value "$key")
            # Маски могут печататься с добавленными ведущими нулями.
            if [[ $key == */rps_cpus || $key == */xps_cpus ]]; then
                current=${current//,/}; old=${old//,/}
                while [[ ${#current} -gt 1 && $current == 0* ]]; do current=${current#0}; done
                while [[ ${#old} -gt 1 && $old == 0* ]]; do old=${old#0}; done
            fi
            [[ $current == "$old" ]];;
        coalesce)
            local args=(); read -r -a args <<< "$old"
            current=$(ethtool -c "$iface") || return 1
            local changed=() i value
            for ((i=0; i<${#args[@]}; i+=2)); do
                value=$(coal_value "$current" "${args[i]}")
                if [[ $value != "${args[i+1]}" ]]; then changed+=("${args[i]}" "${args[i+1]}"); fi
            done
            if (( ${#changed[@]} )); then ethtool -C "$iface" "${changed[@]}" || return 1; fi
            current=$(ethtool -c "$iface") || return 1
            for ((i=0; i<${#args[@]}; i+=2)); do
                value=$(coal_value "$current" "${args[i]}")
                [[ $value == "${args[i+1]}" ]] || return 1
            done;;
        eee)
            current=$(ethtool --show-eee "$iface") || return 1
            [[ $(eee_value "$current") != "$old" ]] || return 0
            ethtool --set-eee "$iface" eee "$old" || return 1
            current=$(ethtool --show-eee "$iface") || return 1
            [[ $(eee_value "$current") == "$old" ]];;
        rule)
            # Идемпотентный откат, в том числе если добавление не успело выполниться.
            if ethtool -n "$iface" rule "$key" >/dev/null 2>&1; then
                ethtool -N "$iface" delete "$key"
            else
                # Убедиться, что чтение правил вообще работает, а не скрыть ошибку драйвера.
                current=$(ethtool -n "$iface") || return 1
                ! awk '$1=="Filter:" {print $2}' <<< "$current" | grep -qx "$key"
            fi;;
        service) systemctl start irqbalance.service && systemctl is-active --quiet irqbalance.service;;
        link) ip link set dev "$iface" "$old";;
        *) say "Неизвестная запись журнала $kind"; return 1;;
    esac
}
secure_state() {
    [[ $1 == "$RUN_ROOT"/session.* && -d $1 && ! -L $1 &&
       $(stat -c %u "$RUN_ROOT") == 0 && $(stat -c %a "$RUN_ROOT") == 700 &&
       $(stat -c %u "$1") == 0 && $(stat -c %a "$1") == 700 ]] || die 'Неверная папка восстановления.'
}
restore_session() {
    local state=$1 iface saved_index line kind key old i failed=0 network_ok=1
    local entries=()
    secure_state "$state"
    exec 8> "$state/restore.lock"; flock 8
    [[ ! -e $state/restored ]] || return 0
    # Не менять карту, если после отключения USB её имя получила другая карта.
    iface=$(cat "$state/interface"); saved_index=$(cat "$state/ifindex")
    if [[ $(read_value "$SYS_NET/$iface/ifindex") != "$saved_index" ]]; then network_ok=0; fi
    while IFS= read -r line; do entries+=("$line"); done < "$state/journal"
    for ((i=${#entries[@]}-1; i>=0; i--)); do
        IFS=$'\t' read -r kind key old <<< "${entries[i]}"
        if (( !network_ok )) && { [[ $kind == coalesce || $kind == eee || $kind == rule || $kind == link ]] ||
            [[ $kind == sys && ( $key == "$SYS_NET/"* || $key == "$PROC/irq/"* ) ]]; }; then
            say "FAIL: карта отключена/заменена: $kind $key"; failed=1; continue
        fi
        if restore_one "$kind" "$key" "$old"; then say "RESTORED $kind $key"
        else say "FAIL RESTORE $kind $key (исходное: $old)"; failed=1; fi
    done
    if (( failed )); then
        say "Откат неполный. Журнал: $state/journal. Повтор: sudo bash start.sh restore"
        return 1
    fi
    touch "$state/restored"
    say 'Исходные настройки восстановлены.'
}
stop_child() {
    local state=$1 pid token i
    [[ -s $state/child ]] || return 0
    read -r pid token < "$state/child"
    if same_process "$pid" "$token"; then
        kill -TERM "$pid" 2>/dev/null || true
        # Большой CSV после длинного прогона может записываться десятки секунд.
        for ((i=0; i<120; i++)); do
            same_process "$pid" "$token" || return 0
            if (( i == 5 )); then say 'Жду завершения программы и сохранения результатов...'; fi
            sleep 1
        done
        if same_process "$pid" "$token"; then
            say 'Программа не завершилась за 120 с: SIGKILL. CSV может быть неполным.'
            kill -KILL "$pid" 2>/dev/null || true
        fi
    fi
}
watch_session() {
    local state=$1 parent=$2 token=$3
    trap '' HUP INT TERM
    touch "$state/watch-ready"
    while same_process "$parent" "$token"; do
        [[ ! -e $state/restored ]] || return 0
        sleep 2
    done
    stop_child "$state"
    restore_session "$state"
}
run_gate() {
    local state=$1 parent=$2 token=$3 own_token
    shift 3
    own_token=$(pid_token "$$")
    printf '%s %s\n' "$$" "$own_token" > "$state/child.tmp"
    mv "$state/child.tmp" "$state/child"
    while [[ ! -e $state/go ]]; do
        [[ ! -e $state/restored ]] && same_process "$parent" "$token" || return 1
        sleep 0.1
    done
    [[ ! -e $state/restored ]] && same_process "$parent" "$token" || return 1
    exec "$@"
}
coal_value() {
    local text=$1 key=$2
    case $key in
        adaptive-rx) awk '$1=="Adaptive" && $2=="RX:" {print $3; exit}' <<< "$text";;
        adaptive-tx) awk '$1=="Adaptive" {for(i=1;i<NF;i++) if($i=="TX:"){print $(i+1);exit}}' <<< "$text";;
        *) awk -v key="$key:" '$1==key {print $2;exit}' <<< "$text";;
    esac
}
eee_value() {
    case $1 in *'EEE status: enabled'*) printf 'on\n';; *'EEE status: disabled'*) printf 'off\n';; esac
}
tune_card() {
    local text key old target loc used eee
    have ethtool || { say 'SKIP ethtool: утилита не установлена'; return 0; }
    # Один снимок и одна запись отката: драйвер может менять связанные поля вместе.
    text=$(ethtool -c "$iface" 2>/dev/null) || text=''
    local originals=() targets=()
    for key in adaptive-rx adaptive-tx rx-usecs tx-usecs rx-frames tx-frames; do
        old=$(coal_value "$text" "$key")
        case $key in
            adaptive-*) [[ $old == on || $old == off ]] || continue; target=off;;
            *-usecs) [[ $old =~ ^[0-9]+$ ]] || continue; target=0;;
            *-frames) [[ $old =~ ^[0-9]+$ ]] || continue; target=1;;
        esac
        originals+=("$key" "$old"); targets+=("$key" "$target")
    done
    if (( ${#originals[@]} )); then
        record coalesce - "${originals[*]}"
        # По одному: неподдерживаемый параметр не блокирует остальные.
        for ((key=0; key<${#targets[@]}; key+=2)); do
            if ethtool -C "$iface" "${targets[key]}" "${targets[key+1]}"; then
                say "SET ${targets[key]} = ${targets[key+1]}"
            else say "SKIP ${targets[key]} (драйвер отказал)"; fi
        done
    fi
    text=$(ethtool --show-eee "$iface" 2>/dev/null) || text=''
    eee=$(eee_value "$text")
    if [[ $eee == on ]]; then
        record eee - on
        if ethtool --set-eee "$iface" eee off; then say 'SET EEE off'
        else say 'SKIP EEE (драйвер отказал)'; fi
    fi
    # Направить только лабораторный EtherType в нужную очередь, если NIC умеет.
    # Число каналов и чужие правила не меняются.
    if (( rx_count > 1 )); then
        if text=$(ethtool -n "$iface" 2>/dev/null); then
            used=$(awk '$1=="Filter:" {print $2}' <<< "$text")
            for ((loc=0; loc<32; loc++)); do
                if ! grep -qx "$loc" <<< "$used"; then break; fi
            done
            if (( loc < 32 )); then
                # Отдельная запись позволяет откатить правило до остальных полей.
                record rule "$loc" -
                if ethtool -N "$iface" flow-type ether proto 0x88b5 action "$queue" loc "$loc"; then
                    say "SET EtherType 0x88b5 -> queue $queue (правило $loc)"
                else
                    # Журнал остаётся неизменным: откат допускает отсутствие правила.
                    say 'SKIP фильтр очереди. Если READY timeout, смотри отчёт и инструкцию.'
                fi
            fi
        else say 'SKIP фильтр очереди: карта не поддерживает ethtool -n.'; fi
    fi
}
tune_cpus_irqs() {
    local n path policy irq allow_irqs=1 pref old
    local policies=' '
    # Сначала журнал EPP, затем governor: откат выполняется в обратном порядке.
    for n in "$cpu" "$irq_cpu"; do
        policy=$(readlink -f "$SYS_CPU/cpu$n/cpufreq" 2>/dev/null) || continue
        [[ -d $policy && $policies != *" $policy "* ]] || continue
        policies+="$policy "
        pref=$policy/energy_performance_preference; old=$(read_value "$pref")
        if [[ -w $pref && -n $old ]]; then record sys "$pref" "$old"; fi
        if grep -qw performance "$policy/scaling_available_governors" 2>/dev/null; then
            tune_sys "$policy/scaling_governor" performance
        fi
        if [[ -w $pref && -n $old ]]; then
            if write_sys "$pref" performance; then say "SET $pref = performance"
            else say 'SKIP energy_performance_preference'; fi
        fi
    done
    # AF_XDP уже привязан к своей очереди: дополнительное программное распределение не нужно.
    tune_sys "$SYS_NET/$iface/queues/rx-$queue/rps_cpus" 0
    tune_sys "$SYS_NET/$iface/queues/tx-$queue/xps_cpus" 0
    # MSI/MSI-X принадлежат конкретному устройству; общие legacy IRQ не трогаем.
    local irqs=("$SYS_NET/$iface/device/msi_irqs/"[0-9]*)
    if [[ ! -e ${irqs[0]} ]]; then say 'SKIP IRQ: нет отдельных MSI/MSI-X'; return 0; fi
    if have systemctl && systemctl is-active --quiet irqbalance.service; then
        record service irqbalance active
        if ! systemctl stop irqbalance.service; then allow_irqs=0; fi
    elif have pgrep && pgrep -x irqbalance >/dev/null; then
        say 'SKIP IRQ: irqbalance запущен вне systemd'; allow_irqs=0
    fi
    (( allow_irqs )) || return 0
    for path in "${irqs[@]}"; do
        irq=${path##*/}
        tune_sys "$PROC/irq/$irq/smp_affinity_list" "$irq_cpu"
    done
}
wait_link() {
    local i
    for ((i=0; i<20; i++)); do
        if [[ $(read_value "$SYS_NET/$iface/carrier") == 1 ]]; then return 0; fi
        sleep 1
    done
    die 'Нет соединения за 20 секунд. Проверь кабель и коммутатор.'
}
cleanup() {
    local rc=$? restore_rc=0
    trap - EXIT; trap '' INT TERM HUP
    set +e
    tuning_log=''
    stop_child "$state"
    if [[ -n ${child:-} ]]; then
        # Прямой дочерний процесс ещё не reap-нут: его PID нельзя переиспользовать.
        # Это закрывает окно между запуском gate и записью его PID в журнал.
        kill -TERM "$child" 2>/dev/null
        wait "$child" 2>/dev/null
    fi
    bash "$state/runner.sh" __restore "$state" > "$out/restore.txt" 2>&1
    restore_rc=$?
    cat "$out/restore.txt"
    snapshot > "$out/after.txt" 2>&1
    cp "$state/journal" "$out/original.tsv"
    if (( restore_rc )); then rc=1; fi
    if [[ ${SUDO_UID:-} =~ ^[0-9]+$ && ${SUDO_GID:-} =~ ^[0-9]+$ ]]; then
        chown -R "$SUDO_UID:$SUDO_GID" "$out"
    fi
    say "Результаты и отчёт: $out"
    exit "$rc"
}
main() {
    [[ $(uname -s) == Linux ]] || die 'Этот скрипт запускается на Linux.'
    case ${1:-} in
        -h|--help|help) usage; return;;
        build) build_local; return;;
        __restore) (( EUID == 0 )) || die 'Нужен root'; restore_session "$2"; return;;
        __watch) (( EUID == 0 )) || die 'Нужен root'; secure_state "$2"; watch_session "$2" "$3" "$4"; return;;
        __gate) (( EUID == 0 )) || die 'Нужен root'; secure_state "$2"; shift; run_gate "$@"; return;;
    esac
    for tool in ip flock stat awk grep readlink nohup; do have "$tool" || die "Нет команды $tool"; done
    if [[ ${1:-} == check ]]; then
        iface=${2:-}; [[ -n $iface ]] || select_iface
        check_iface "$iface"; snapshot; return
    fi
    (( EUID == 0 )) || die 'Запусти sudo bash start.sh'
    [[ -z ${SSH_CONNECTION:-}${SSH_CLIENT:-} ]] || die 'Запускай с клавиатуры этого ПК, не через SSH.'
    [[ ! -L $RUN_ROOT ]] || die 'Неверная папка /run/ring-lab'
    mkdir -p "$RUN_ROOT"
    [[ $(stat -c %u "$RUN_ROOT") == 0 && $(stat -c %a "$RUN_ROOT") == 700 ]] ||
        die 'Папка /run/ring-lab должна принадлежать root и иметь права 700.'
    exec 9> "$RUN_ROOT/global.lock"
    flock -n 9 || die 'Другой start.sh уже работает на этом компьютере.'
    local path pending=0
    for path in "$RUN_ROOT"/session.*; do
        [[ -d $path && ! -e $path/restored ]] || continue
        pending=1
        if [[ ${1:-} == restore ]]; then
            stop_child "$path"
            bash "$path/runner.sh" __restore "$path" || return 1
        fi
    done
    if [[ ${1:-} == restore ]]; then say 'Проверка восстановления завершена.'; return; fi
    (( !pending )) || die 'Есть незавершённый опыт. Сначала sudo bash start.sh restore'
    local id='' iface='' seconds=600 run=1 profile=tune cpu='' irq_cpu='' queue=0 nodes=3 bytes=1024
    local mode=auto xdp=native rt=0 startup=600 capacity='' diagnose=1 isolation=auto child=''
    if (( $# == 0 )); then
        [[ -t 0 ]] || die 'Для вопросов нужен терминал. Или передай номер, карту, время и опыт.'
        read -r -p 'Номер этого компьютера (1, 2 или 3): ' id
        select_iface
        local answer
        read -r -p 'Длительность в секундах [600]: ' answer; seconds=${answer:-600}
        read -r -p 'Общий номер опыта на всех ПК [1]: ' answer; run=${answer:-1}
    else
        (( $# >= 4 )) || { usage; die 'Нужны номер, карта, секунды и номер опыта.'; }
        id=$1; iface=$2; seconds=$3; run=$4; shift 4
    fi
    while (( $# )); do
        case $1 in
            --no-isolation) isolation=off; shift; continue;;
            --require-isolation) isolation=required; shift; continue;;
            --no-diagnose) diagnose=0; shift; continue;;
            --diagnose) diagnose=1; shift; continue;;
            --profile|--cpu|--irq-cpu|--queue|--nodes|--bytes|--startup-sec|--mode|--xdp|--rt|--max-cycles)
                (( $# >= 2 )) || die "Нет значения $1";;
            *) die "Неизвестный параметр $1";;
        esac
        case $1 in
            --profile) profile=$2;; --cpu) cpu=$2;; --irq-cpu) irq_cpu=$2;;
            --queue) queue=$2;; --nodes) nodes=$2;; --bytes) bytes=$2;; --startup-sec) startup=$2;;
            --mode) mode=$2;; --xdp) xdp=$2;; --rt) rt=$2;; --max-cycles) capacity=$2;;
        esac
        shift 2
    done
    number_between "$nodes" 2 10 && number_between "$id" 1 "$nodes" || die 'Проверь номера узлов.'
    number_between "$seconds" 1 3600 && number_between "$run" 1 999999999 || die 'Проверь время и номер опыта.'
    number_between "$queue" 0 255 && number_between "$bytes" 1 1460 || die 'Неверная очередь или размер блока.'
    number_between "$startup" 1 3600 && number_between "$rt" 0 98 || die 'Неверное ожидание старта или RT.'
    [[ $profile == tune || $profile == base ]] || die 'Профиль tune или base.'
    [[ $mode == auto || $mode == copy || $mode == zero ]] || die 'Режим auto, copy или zero.'
    [[ $xdp == native || ( $xdp == skb && $mode == copy ) ]] || die 'Для --xdp skb нужен --mode copy.'
    if [[ $profile == base && $isolation == required ]]; then die 'Для изоляции используй tune'; fi
    check_iface "$iface"
    [[ -d $SYS_NET/$iface/queues/rx-$queue ]] || die 'Такой RX-очереди нет.'
    local rx_queues=("$SYS_NET/$iface"/queues/rx-*) rx_count
    rx_count=${#rx_queues[@]}
    choose_cpus
    cd "$HERE"
    # Собирать на каждом ПК: флаги march=native соответствуют именно его CPU.
    local exe=./ring-local
    if have g++; then build_local
    else
        [[ $(uname -m) == x86_64 && -f ring-amd64 ]] || die 'Нужен g++ для сборки на этом CPU.'
        exe=./ring-amd64; chmod u+x "$exe"; say 'g++ отсутствует: использую готовый ring-amd64.'
    fi
    "$exe" --help >/dev/null
    if [[ -z $capacity ]]; then
        capacity=$((seconds*64000+100000))
        (( capacity <= 100000000 )) || capacity=100000000
    fi
    number_between "$capacity" 1 100000000 || die 'max-cycles: 1..100000000'
    local available_kb disk_kb need_kb
    available_kb=$(awk '/^MemAvailable:/{print $2}' "$PROC/meminfo")
    need_kb=65536
    if (( id == 1 )); then need_kb=$((need_kb+capacity*8/1024)); fi
    [[ $available_kb =~ ^[0-9]+$ ]] && (( available_kb > need_kb+65536 )) || die 'Недостаточно свободной памяти. Уменьши время/max-cycles.'
    disk_kb=$(df -Pk . | awk 'END{print $4}')
    need_kb=10240
    if (( id == 1 )); then need_kb=$((need_kb+capacity*96/1024)); fi
    (( disk_kb > need_kb )) || die 'Мало места для CSV. Уменьши время/max-cycles или освободи диск.'
    local out="$HERE/results/run-${run}-node-${id}" state
    mkdir -p -m 755 results
    mkdir "$out" || die 'Этот опыт уже есть. Укажи новый общий номер на всех ПК.'
    state=$(mktemp -d "$RUN_ROOT/session.XXXXXXXX")
    printf '%s\n' "$iface" > "$state/interface"
    cat "$SYS_NET/$iface/ifindex" > "$state/ifindex"
    : > "$state/journal"
    cp -- "$SELF" "$state/runner.sh"; chmod 700 "$state/runner.sh"
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    trap 'exit 129' HUP
    # Watchdog живёт на другом физическом ядре, если оно доступно.
    local parent_token
    parent_token=$(pid_token "$$")
    if have taskset; then
        nohup taskset -c "$irq_cpu" bash "$state/runner.sh" __watch "$state" "$$" "$parent_token" \
            9>&- </dev/null > "$state/watchdog.log" 2>&1 &
    else
        nohup bash "$state/runner.sh" __watch "$state" "$$" "$parent_token" \
            9>&- </dev/null > "$state/watchdog.log" 2>&1 &
    fi
    local watchdog=$!
    kill -0 "$watchdog" || die 'Не удалось запустить процесс восстановления.'
    local attempt
    for ((attempt=0; attempt<30; attempt++)); do
        [[ ! -e $state/watch-ready ]] || break
        kill -0 "$watchdog" 2>/dev/null || die 'Процесс восстановления завершился с ошибкой.'
        sleep 0.1
    done
    [[ -e $state/watch-ready ]] || die 'Процесс восстановления не подтвердил готовность.'
    say "Узел $id/$nodes, $iface, CPU $cpu, CPU сети $irq_cpu, профиль $profile, $seconds с."
    say "Папка восстановления: $state"
    snapshot > "$out/before.txt" 2>&1 || true
    printf 'node=%s\ninterface=%s\ncpu=%s\nirq_cpu=%s\nprofile=%s\nseconds=%s\nrun=%s\n' \
        "$id" "$iface" "$cpu" "$irq_cpu" "$profile" "$seconds" "$run" > "$out/launch.txt"
    local flags
    flags=$(read_value "$SYS_NET/$iface/flags")
    [[ $flags =~ ^0x[0-9a-fA-F]+$ ]] || die 'Не удалось прочитать состояние карты; возможно, её отключили.'
    if (( (flags & 1) == 0 )); then
        record link - down
        ip link set dev "$iface" up
    fi
    wait_link
    if [[ $profile == tune ]]; then
        # Изменения выполняются в основной оболочке. Subshell в pipeline мог бы
        # продолжить настройку после гибели родителя и обогнать восстановление.
        tuning_log=$out/tuning.txt
        : > "$tuning_log"
        tune_card
        tune_cpus_irqs
        tuning_log=''
    fi
    wait_link
    # EEE/драйвер могли перезапустить согласование; служебное ожидание вне замера.
    sleep 2
    local speed duplex
    speed=$(read_value "$SYS_NET/$iface/speed"); duplex=$(read_value "$SYS_NET/$iface/duplex")
    say "Соединение: $speed Мбит/с, $duplex."
    if [[ $speed =~ ^[0-9]+$ ]] && (( speed < 1000 )); then
        say 'ВНИМАНИЕ: при 100 Мбит/с цикл с 3 узлами и 1024 байтами не уложится в 200 мкс.'
    fi
    if [[ $duplex != full ]]; then say 'ВНИМАНИЕ: full duplex не подтверждён.'; fi
    snapshot > "$out/active.txt" 2>&1 || true
    ulimit -l unlimited || die 'Не удалось разрешить блокировку памяти.'
    if (( rt > 0 )); then say 'RT включён вручную: возможны задержки из-за RT throttling. По умолчанию RT=0.'; fi
    say "Запускай остальных участников с тем же номером $run и временем $seconds. Ожидание $startup с."
    say 'Ctrl+C завершит программу и восстановит настройки. После замера дождись сохранения CSV.'
    local args=(--id "$id" --nodes "$nodes" --interface "$iface" --cpu "$cpu" --queue "$queue"
        --duration-sec "$seconds" --run "$run" --bytes "$bytes" --rt "$rt" --mode "$mode" --xdp "$xdp"
        --startup-sec "$startup" --max-cycles "$capacity" --out "$out/cycles.csv")
    if (( diagnose )); then args+=(--diagnose); fi
    # Рукопожатие через gate: watchdog узнает PID до любого изменения в C++.
    bash "$state/runner.sh" __gate "$state" "$$" "$parent_token" "$exe" "${args[@]}" 9>&- &
    child=$!
    for ((attempt=0; attempt<30; attempt++)); do
        [[ ! -s $state/child ]] || break
        kill -0 "$child" 2>/dev/null || die 'Не удалось подготовить запуск C++.'
        sleep 0.1
    done
    [[ -s $state/child ]] || die 'Нет подтверждения PID программы.'
    printf 'diagnose=%s\n' "$diagnose" >> "$out/launch.txt"
    if [[ $profile == tune && $isolation != off ]]; then
        if ! reserve_partition; then
            if grep -q '^partition' "$state/journal"; then
                release_partition || die 'Не удалось снять частичную изоляцию'
            fi
            say 'SKIP isolation — изоляция недоступна, остаётся привязка к CPU'
            echo isolation=unavailable >> "$out/launch.txt"
            if [[ $isolation == required ]]; then die 'Строгий запуск отменён'; fi
        fi
    else
        echo isolation=off >> "$out/launch.txt"
    fi
    touch "$state/go"
    local rc=0
    wait "$child" || rc=$?
    child=''
    if [[ -d $CG/ring-${state##*/} ]]; then
        printf 'partition_at_exit=%s\n' "$(read_value "$CG/ring-${state##*/}/cpuset.cpus.partition")" >> "$out/launch.txt"
    fi
    if (( rc == 2 )); then say 'Обмен завершён, но есть превышения 200 мкс. Все они сохранены.'; fi
    # EXIT вызывается внутри main: его локальные state/out доступны обработчику.
    exit "$rc"
}

build_local() (
    cd "$HERE"
    have g++ || die 'Для сборки нужен g++.'
    local tmp
    tmp=$(mktemp ./ring-local.XXXXXX)
    trap 'rm -f -- "$tmp"' EXIT
    g++ -std=c++17 -O3 -march=native -Wall -Wextra main.cpp -o "$tmp"
    mv -f -- "$tmp" ring-local
    say 'Готов ring-local.'
)

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then main "$@"; fi
