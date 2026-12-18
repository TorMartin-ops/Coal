"""Shell workloads that kbench.py records and prof/shprof.py profiles: many small files, the way an agent makes them.

Each entry is (name, script, base): the script runs as `/bin/sh /w.sh` in a fresh guest, and the cost of the workload
is that run minus the run of `base` (None: a shell that only runs `true`), so boot and the shell's start cancel out.
"""
TREE = "/root/R/t"
CREATE = ('mkdir -p %s && cd %s && i=0; while [ $i -lt 200 ]; do mkdir d$i; j=0; while [ $j -lt 10 ]; do '
          'echo "file $i $j line one" > d$i/f$j.txt; echo "second line of $i $j" >> d$i/f$j.txt; '
          '[ $j -eq 3 ] && [ $((i %% 10)) -eq 0 ] && echo NEEDLE >> d$i/f$j.txt; j=$((j+1)); done; i=$((i+1)); done\n'
          % (TREE, TREE))
APPEND = "cd %s && for f in */*.txt; do echo appended >> $f; done\n" % TREE
WALK = "cd %s && find . -type f | wc -l\n" % TREE

SCRIPTS = {
    "true": "true\n",
    "smallfile_create_2000": CREATE,                     # 200 directories of 10 two-line files, one shell loop
    "smallfile_append_2000": CREATE + APPEND,            # then one more line onto each of them
    "tree_walk_2200": CREATE + WALK,                     # then find over the 2200 entries
}
BASE = {"true": None, "smallfile_create_2000": "true", "smallfile_append_2000": "smallfile_create_2000",
        "tree_walk_2200": "smallfile_create_2000"}
ORDER = ["true", "smallfile_create_2000", "smallfile_append_2000", "tree_walk_2200"]
