# Zone and area names

The panel does not send names as text. It sends **word numbers**, and there are
two kinds:

- Words your installer typed in. The device reads these from the panel, so they
  always work.
- Words from the panel's built-in library. The panel only gives the number. The
  text belongs to the vendor's language pack, which is not included here.

If a name uses a built-in word the device does not know, it shows "Zone 5" or
"Area 2" instead. Everything else works normally.

## Add your own words

1. Open **Logs** in the web interface after the panel has connected. For each
   unnamed zone or area it lists the missing word numbers.
2. Look up what your keypad shows for that zone. You usually need only a few
   words.
3. Put them in a text file, one per line, with a **TAB** between number and
   text (these are made-up examples):

   ```
   12	Kitchen
   34	Door
   ```

4. Build it in, from the project folder:

   ```bash
   python3 tools/gen_words.py my_words.tsv
   idf.py build
   ```

5. [Upload the new firmware](FIRMWARE_UPDATES.md).

The numbers differ per panel language. The generated file,
`main/panel/ats_words_local.inc`, is ignored by git. Please do not submit word
lists copied from vendor software.
