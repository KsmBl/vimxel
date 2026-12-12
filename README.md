# vimxel

A small terminal spreadsheet in C (ncurses + zlib) with vim keybindings, formulas, tabs,
number formats, styles, mouse support and `.ods` / `.xlsx` import/export.

![Budget overview with formats, styles, frozen header and tabs](screenshots/overview.png)

| Visual selection with live Sum / Avg / Count | Picking a formula range with the keyboard |
|---|---|
| ![Visual selection](screenshots/visual.png) | ![Formula reference picking](screenshots/formula.png) |

![Second tab with dates and currency](screenshots/tabs.png)

## Install

```sh
git clone https://github.com/KsmBl/vimxel.git
cd vimxel
./install.sh            # installs to /usr/local (asks for sudo)
./install.sh --user     # or: installs to ~/.local, no root needed
```

The installer checks for a C compiler, `make`, ncurses (wide-character) and zlib, and offers to
install missing ones with your package manager (apt, pacman, dnf, zypper, apk, xbps or Homebrew;
`--deps` does it without asking). It warns if the install folder is not in your `PATH`.
Remove vimxel with `./install.sh --uninstall` (add `--user` or `--prefix DIR` if you used them).

To build by hand instead:

```sh
# Debian/Ubuntu: sudo apt install build-essential libncurses-dev zlib1g-dev
# Arch:          sudo pacman -S base-devel ncurses zlib
# Fedora:        sudo dnf install gcc make ncurses-devel zlib-devel
make
./vimxel examples/budget.vxl     # try the demo workbook
./vimxel mydata.ods              # or any .vxl / .ods / .xlsx / .csv / .tsv file
```

Press `F1` or type `:help` inside the program for the key reference (scroll with `j`/`k`).

## Keys

| Area    | Keys |
|---------|------|
| Move    | `hjkl`/arrows, `w b { }` jump to the edge of a data block, `gg` `G` `5G`, `0 ^ $`, `H M L`, `^d ^u ^f ^b ^e ^y`, `zz zt zb`, `:B12`, `:Sheet2!A1` |
| Edit    | `i`/`a`/`Enter` edit the cell, `s`/`cc` replace it, `=` start a formula |
| Insert mode | `Esc` commit, `Enter` commit and go down (back to the column where your Tab run started), `Tab`/`S-Tab` commit and go right/left, `^C` cancel |
| Picking references | While typing a formula, right after `= + - * / ( ,` and similar, the arrow keys move a picker and insert the reference (`B3`). `Shift+arrows` extend it to a range (`B2:B5`). Clicking or dragging with the mouse does the same |
| Clear   | `x`, `dd`, `D` (to end of row). Clearing keeps the cell's format, like Excel |
| Rows    | `o`/`O` insert below/above, `dr` delete, `yr` yank |
| Columns | `A`/`I` insert right/left, `dc` delete, `yc` yank, `<` `>` width, `:width N` |
| Copy    | `yy` yank cell, `p`/`P` paste. Text, formats and styles are copied. Relative refs shift like Excel; `$A$1` stays fixed |
| Fill    | `gd` copy from the cell above, `gr` copy from the cell to the left (`5gd` fills 5 cells) |
| Visual  | `v`/`V`/`^v`, `y` yank, `d` clear (`V`: delete rows), `p` paste/fill, `o` other corner. The status bar shows Sum/Avg/Count |
| Visual fill | `^d` fill down and `^r` fill right (like Excel's Ctrl-D/Ctrl-R). `S` fills a **series** from the first cells: `1, 2 →` `3 4 5…`, `Jan →` `Feb Mar…`, `Mon`/`Montag →` …, `Item 1 →` `Item 2…`, dates (`2026-01-01, 2026-01-08 →` weekly). Anything else repeats. Also available as `:fill` |
| Tabs    | `gt`/`gT`, `3gt`, `:tabnew [name]`, `:tabclose`, `:tabname NAME`, `:tabmove N` |
| Search  | `/text`, `?text`, `n`/`N`, `:s/old/new/` (whole sheet or selection) |
| Other   | `u`/`^r` undo/redo, `^a`/`^x` increment/decrement (numbers and dates), `:sort`/`:sort!` |
| Freeze  | `:freeze` freezes the rows above and the columns left of the cursor, `:freeze 1` freezes the top row, `:freeze R C`, `:unfreeze` |
| Files   | `:w [file]`, `:saveas file`, `:e file`, `:q`, `:q!`, `:wq`, `ZZ`, `ZQ` |

Counts work as in vim: `3dr`, `5j`, `2>`, `10^a`.

## Mouse

Click to select a cell, drag to select a range, shift-click to extend, double-click to edit,
scroll with the wheel, click a tab to switch to it, click a column or row header to jump to it. While
typing a formula, a click or drag inserts the reference. `:set nomouse` turns it off, which also
gives you the terminal's own text selection back.

## Number formats and styles

Formats and styles apply to the cursor cell or to the visual selection (`v…` then `:fmt …`).

```
:fmt 0.00        1234.50          :fmt date             2026-11-29
:fmt #,##0       1,235            :fmt date:%d.%m.%Y    29.11.2026  (any strftime pattern)
:fmt 0.0%        25.6%            :fmt time / datetime
:fmt €           1,234.50 €       :fmt 0.0 kg           2.5 kg
:fmt $           $1,234.50        :fmt general          (remove the format)
:fmt             (show the current format)

:hl bold   :hl italic underline   :hl red   :hl bg=yellow   :hl fg=white bg=blue
:hl neg=red       (red when the value is negative)
:hl nobold        :hl none        :hl   (show the current style)
```

Colors: `black red green yellow blue magenta cyan white default`. `:set negred` shows all
negative numbers in red.

Typed dates (`2026-11-29`, `29.11.2026`, `2026-11-29 14:30`) become date values, so you can
do math on them (`=A1+7`) and they display as dates automatically. A column at the default width
grows to fit a date or a formatted number when you enter it.

## Formulas

Formulas start with `=`. Operators: `+ - * / ^ %`, `&` (joins text), and `= <> < <= > >=`.
References: `A1`, `$A$1`, ranges `A1:C10`, other tabs `Sheet2!A1` or `'My Tab'!A1`.

Functions: `SUM AVERAGE MIN MAX COUNT COUNTA PRODUCT MEDIAN ROUND ROUNDUP ROUNDDOWN ABS INT
SQRT MOD POWER EXP LN LOG10 SIGN PI IF IFERROR AND OR NOT SUMIF COUNTIF AVERAGEIF LEN LEFT RIGHT
MID UPPER LOWER TRIM CONCAT DATE TODAY NOW YEAR MONTH DAY WEEKDAY`

Errors: `#DIV/0!`, `#REF!`, `#VALUE!`, `#NAME?`, `#NUM!`, `#CYCLE!` (circular reference),
`#ERR!` (syntax error), `#ARGS!` (wrong number of arguments).

Inserting or deleting rows and columns, and renaming tabs, updates the references in every formula.
A leading `'` forces text: `'0042`.

## Files

- `.vxl` (native): plain text that keeps everything (tabs, formulas, formats, styles, widths, freeze panes).
- `.ods`: reads and writes LibreOffice / OpenOffice spreadsheets with tabs, formulas (plus cached
  values, so other programs show results right away), number formats including red negatives, bold/italic/underline,
  font and fill colors, column widths, freeze panes and the active tab. No LibreOffice installation is
  needed. `.osd` is accepted as an alias. Charts, comments, merged cells, borders and conditional
  formatting are not supported and are dropped when you save.
- `.xlsx`: reads and writes Excel workbooks with tabs, formulas (plus cached values), number formats,
  bold/italic/underline, font and fill colors, column widths and freeze panes. Colors are mapped to
  the 8 terminal colors. Charts, borders, merged cells and conditional formatting are not supported
  and are dropped when you save.
- `.csv` / `.tsv`: writing exports the **values of the current tab**. Reading detects `,`, `;` or tab as the separator.

Writing to another file (`:w copy.csv`) doesn't change which file you are editing. `:saveas` does.

## Crash recovery and autosave

While there are unsaved changes, vimxel writes them every second to a swap file next to the
file (`.name.vxl.swp`), or to `~/.cache/vimxel/noname.swp` for an unnamed sheet. If vimxel crashes
or the terminal is closed, the next start offers **Recover / Delete / Edit anyway / Quit**. The swap
file is removed when you quit normally.

`:set autosave=60` also saves the real file every 60 seconds while there are changes (off by default).

## Configuration

`~/.config/vimxel/vimxelrc` (or `$XDG_CONFIG_HOME/vimxel/vimxelrc`, or `~/.vimxelrc`) holds ex
commands, one per line. Lines starting with `"` or `#` are comments.

```vim
" defaults
set colwidth=12
set autosave=60
set negred
" set nomouse
" set noswap

" colors: header headercur cursor selection error tab normal insert visual info pick
color cursor black green
color selection white magenta

" single-key, non-recursive mappings for normal and visual mode
map <C-s> :w<CR>
map Q :wq<CR>
map B :hl bold<CR>
```

Key names you can use in `map`: `<CR> <Esc> <Tab> <Space> <BS> <Del> <Up> <Down> <Left> <Right>
<Home> <End> <PageUp> <PageDown> <C-x> <F1>…<F12> <lt> <Bar>`. All of these commands also work
on the `:` line.
