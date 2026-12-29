# data/census/ — Census

- `fetch.py` — downloads the person file of the Census Bureau and writes `raw/person.tbl`
- `schema.json` — declared schema
- `race_codes.csv` — race code and the race groups it stands for

One table with the 3,373,378 person records of the 2022 American Community Survey 1-year Public Use Microdata
Sample (all states and DC), in file order:

| column | values | from the PUMS columns |
|---|---|---|
| `sex` | 0 male, 1 female | `SEX` |
| `hispanic` | 0 Hispanic, 1 not Hispanic | `HISP` (`01` is not Hispanic) |
| `race` | 0 to 62, see below; declared domain 0 to 63 | `RACWHT`, `RACBLK`, `RACAIAN`, `RACASN`, `RACNH` or `RACPI`, `RACSOR` |
| `age` | declared domain 0 to 114 (the largest value in the file is 97) | `AGEP` |

A race value is a non-empty combination of six groups: White, Black, American Indian and Alaska Native (AIAN),
Asian, Native Hawaiian and Other Pacific Islander (NHPI), and some other race (SOR). The 63 combinations are
numbered by how many groups they contain (one group: 0-5, two: 6-20, three: 21-40, four: 41-55, five: 56-61, six:
62), and within the same number in the binary order of the group list, White lowest. In this order, every race condition
of the queries is one range of codes. The order uses the queries and the list of groups, not the records.

Source: U.S. Census Bureau, 2022 ACS 1-Year PUMS, `csv_pus.zip` (591,122,084 bytes),
<https://www2.census.gov/programs-surveys/acs/data/pums/2022/1-Year/>.
