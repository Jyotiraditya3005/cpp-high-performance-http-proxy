# Comparing against other proxies

`run_compare.sh` runs our load scenarios against NGINX, HAProxy, Squid and Envoy if they are
installed, and skips the rest. Squid is a forward proxy, NGINX/HAProxy/Envoy are reverse proxies,
so the workloads are not identical: compare like with like (NGINX with our reverse mode, Squid
with our forward mode) and write the differences down next to any figures.

Status: scaffolding only. No results have been produced or published, and `load_test.py` needs
an `--external` option (target an already-running proxy) that has not been added yet; the script
will fail until it is. `envoy.yaml` has not been written.
