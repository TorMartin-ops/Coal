# Workload: programs that change users: runuser, su (through PAM), setpriv, capsh, python's setgroups and subprocess users, ipcs.
# It writes /etc/passwd, group and shadow, so it only runs in a guest; the expected output (w_privs.expected) was made on Linux in a
# mount namespace with a private copy of /etc.
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C TZ=UTC PYTHONDONTWRITEBYTECODE=1
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
chmod 755 "$W"
exec 2>&1 </dev/null
printf 'root:x:0:0:root:/root:/usr/bin/bash\nworker:x:1500:1500:worker:/tmp:/usr/bin/bash\n' > /etc/passwd
printf 'root:x:0:\nworker:x:1500:\nbuilders:x:1600:worker\nreaders:x:1601:other,worker\nothers:x:1602:other\n' > /etc/group
printf 'root:*:19000:0:99999:7:::\nworker:*:19000:0:99999:7:::\n' > /etc/shadow
chmod 640 /etc/shadow
echo secret > readers.txt; chown 0:1601 readers.txt; chmod 640 readers.txt
echo secret > others.txt; chown 0:1602 others.txt; chmod 640 others.txt
echo "@@BEGIN"
stat -c '%n %u:%g %a' readers.txt others.txt
echo "== root"
id
echo "== runuser"
runuser -u worker -- id
runuser -u worker -- cat readers.txt
runuser -u worker -- cat others.txt
runuser -u worker -- bash -c 'echo x > readers.txt'
runuser worker -c 'id -un; id -G; grep -E "^(Uid|Gid|Groups|CapEff|CapPrm):" /proc/self/status'
echo "== su"
su worker -c 'id; cat others.txt; echo "rc $?"'
su - worker -c 'pwd; echo $USER'
echo "== setpriv"
setpriv --reuid 1500 --regid 1500 --init-groups id
setpriv --reuid 1500 --regid 1500 --init-groups cat readers.txt
setpriv --reuid 1500 --regid 1500 --init-groups test -r readers.txt; echo "test -r $?"
setpriv --reuid 1500 --regid 1500 --clear-groups cat readers.txt
setpriv --reuid 1500 --regid 1500 --groups 1601,7 --bounding-set -all --inh-caps -all setpriv --dump
echo "== capsh"
touch mine
capsh --drop=cap_chown -- -c 'chown 5 mine; chmod 600 mine; echo "rc $?"'
capsh --drop=cap_dac_override,cap_dac_read_search -- -c 'cat mine; chown 1500 mine; cat mine'
capsh --has-p=cap_chown && echo "has cap_chown"
echo "== python"
python3.12 -u - <<'PYEOF'
import os, subprocess
print(os.getgroups())
print(subprocess.run(["id"], user="worker", group="worker", extra_groups=["others", 9], capture_output=True, text=True).stdout.strip())
if os.fork() == 0:
    os.initgroups("worker", 1500); os.setgid(1500); os.setuid(1500)
    print(sorted(os.getgroups()), os.access("readers.txt", os.R_OK), os.access("others.txt", os.R_OK), flush=True)
    try:
        os.setgroups([0])
    except PermissionError as e:
        print("setgroups:", e.strerror, flush=True)
    os._exit(0)
os.wait()
PYEOF
echo "@@END 6"
