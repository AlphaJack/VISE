# Catalogue items from a template (`items` in `*.modshop.json`)

A car added to the game often needs a catalogue item of its own (the item its register and vehicle sheet name, with its own kit), and a mod shop part of its own needs the item it is sold as. An item the game lacks in one of its item, price or unlock files cannot be registered or bought.

A `*.modshop.json` (in `mods/modshop/` or a package's `modshop/` folder) can add such items with a top-level `items` array, beside `parts` or without it:

```json
{
  "schema": "vise.modshop.v1",
  "id": "mycar",
  "items": [
    { "item": "mycar_item", "copy": "0x6f41c811", "prices": "0x89218095", "kit": "0xde04b879" },
    { "item": "mycar_vented_hood", "copy": "0xae64ac90", "kit": "0x1a2b3c4d", "price": 4500 }
  ]
}
```

| Key | Required | Meaning |
| :--- | :--- | :--- |
| `item` | yes | The new item: a name (JOAAT32 of it) or `0x` and 8 hex digits. |
| `copy` | yes | The stock item whose item row, and name row when there is one, the new item gets. |
| `prices` | no | The item whose rows in the price lists and the unlock lists the new item gets. Defaults to `copy`. |
| `kit` | no | The kit (a car's item) or part (a part's item) the new item names in place of the one `copy` names. |
| `price` | no | Integer `0..100000000`: the cash amount of the copied price rows, which `vise.modshop.set_price` can change later. Without it they keep the template's. |

At most 64 items per file. `item` must differ from `copy` and `prices`, and from every other `item` and `parts[].item` of the file.

At startup, on the PSO reader hooks `parts` uses, in each file:

- **Item file** (root `0x756E62E7`): the `copy` row of the item rows (`0xC53812FF`) is copied under `item`, with every word that was `copy` now `item`. With `kit`, the word of the row that names the part is the one where the window glass item's row holds its part (`kModShopGlassPart`); the template's value there, and every other word equal to it, becomes `kit`. The template's name row (`0x50B297C8`) is copied the same way, with its labels.
- **Price file** (root `0x42162344`): the `prices` row is copied in each of the four price lists that has it.
- **Unlock file** (root `0x9D64044E`): the `prices` row is copied in every unlock list (`0xD7010B19`) that holds it, the award lists included.
- **Shop and vehicle files**: a file with `items` only changes nothing there.

A list that lacks the template is left as it is; a list that has `item` already keeps its row (counted as a duplicate). A `copy` missing from the item rows, or a `kit` whose word cannot be found, rejects the file's edit for that manifest, as a failing `parts` edit does, and other manifests still apply.

The game's index of internal names (code to name) is not a PSO file, so a new item is not in it. Not checked in the game yet.
