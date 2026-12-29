# data/forest/ — Forest

- `fetch.py` — downloads the UCI Covertype archive and writes `raw/forest.tbl`
- `schema.json` — declared schema of the stored table

One table of 581,012 rows, one per 30 m x 30 m cell of four wilderness areas in northern Colorado, with the
ten quantitative columns of Covertype in the archive's row order. The data describes terrain, not persons.

The engine stores non-negative integers, so each value is stored minus the lower end of its declared domain:

| column | meaning | declared domain | stored domain |
|---|---|---|---|
| `elevation` | elevation (m) | 1,010 to 4,401 | 0 to 3,391 |
| `aspect` | aspect (degrees) | 0 to 360 | 0 to 360 |
| `slope` | slope (degrees) | 0 to 90 | 0 to 90 |
| `hydro_h` | horizontal distance to water (m) | 0 to 16,383 | 0 to 16,383 |
| `hydro_v` | vertical distance to water (m) | -3,391 to 3,391 | 0 to 6,782 |
| `roads` | horizontal distance to a road (m) | 0 to 16,383 | 0 to 16,383 |
| `shade_9`, `shade_12`, `shade_15` | hillshade at 9 am, noon, 3 pm | 0 to 255 | 0 to 255 |
| `fire` | horizontal distance to a fire ignition point (m) | 0 to 16,383 | 0 to 16,383 |

The elevation domain is the lowest and highest point of Colorado, and the vertical distance spans it. The
horizontal distances have the domain of 14 bits, 0 to 16,383.

Source: Jock Blackard, "Covertype", UCI Machine Learning Repository, 1998, doi:10.24432/C50K5N, licence CC BY
4.0. The archive asks to retain the copyright notice of Jock A. Blackard and Colorado State University.
