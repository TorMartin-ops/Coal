/* One list of applet names, shared by coalbox (dispatch) and sh (completion). */
#ifndef COALBOX_APPLETS_H
#define COALBOX_APPLETS_H

#define APPLET_LIST(X)                                                          \
    X(basename) X(cat) X(clear) X(cp) X(date) X(dirname) X(dmesg) X(echo)       \
    X(env) X(false) X(free) X(grep) X(halt) X(head) X(hexdump) X(ifconfig) X(kill) X(ls)  \
    X(mkdir) X(mkfifo) X(mount) X(mv) X(nc) X(nice) X(nslookup) X(ping) X(poweroff) X(ps) X(pwd) X(reboot) X(rm) X(rmdir)   \
    X(sleep) X(sort) X(sync) X(tail) X(touch) X(true) X(umount) X(uname)        \
    X(uptime) X(wc) X(wget) X(which) X(yes)                                     \
    X(cmp) X(cut) X(diff) X(expr) X(fold) X(nl) X(printf) X(rev) X(seq) X(tee)  \
    X(test) X(tr) X(xxd) X(sed) X(uniq) X(tac) X(xargs) X(sha256sum) X(md5sum) X(gzip) X(gunzip) X(zcat) X(tar) X(ln) X(chmod) X(stat) X(find) X(du) X(df) X(edit) X(top) X(dd)

#endif
