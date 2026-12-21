# Sign in as root on the QEMU serial console. Test images only: the password is random and made per run.
ROOT_PASS="$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')"
wait_serial() { local i; for ((i = 0; i < ${3:-120}; i++)); do grep -q -- "$2" "$1" 2>/dev/null && return 0; sleep 1; done; return 1; }
serial_login() {   # LOG  (stdout must be the guest's serial input)
    wait_serial "$1" "login:"; sleep 1
    echo root; wait_serial "$1" "Password:"; sleep 1
    echo "$ROOT_PASS"; sleep 8
}
