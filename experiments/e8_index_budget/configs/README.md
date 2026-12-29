# configs/ — advisor parameters of E8

`advisor_eps<eps_idx>.json` differs from the default [advisor_params.json](../../../tools/advisor/advisor_params.json),
which E8 uses for eps_idx = 2, only in the privacy budget:

- `epsilon_total` is 1 + eps_idx
- `select_fraction` is 1 / `epsilon_total`, rounded to ten digits, so the selection always gets eps_sel = 1
