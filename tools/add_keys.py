"""Append translation keys to a UTF-16LE CRLF translations file. Run from the
worktree root.

⚠ KEYS HOLDS THIS STINT'S BATCH AND NOTHING ELSE. Every previous batch is
already in the file, and leaving it here is not free: a value that has since
been corrected in the file, by a tooltip pass or a reword, would be sitting in
this list in its OLD form, waiting to be written back over the fix.

⚠ AND THAT IS WHY AN UPDATE HAS TO BE ASKED FOR. A two-item entry adds a key
and never touches one that exists. A three-item entry ends in True and means
"this key's English has been rewritten, put the new text in". An add-only entry
therefore cannot clobber anything, which is what makes a stale line here
harmless rather than destructive.

That is not hypothetical. Updating on difference alone silently put the trailing
full stops back on four Shape tooltips and reverted a fifth string, because this
list still carried the OS-161 batch as it was written before the "no tooltip
ends in a period" pass corrected it in the file (2026-08-08).
"""
import io
import sys

KEYS = [
    # ---- the no-equipment tab (user 2026-10-21) ----
    # With [General] bPhysicalEquip on, tab 0 used to be "Base gear" and that
    # tab lit the very outfit the player had just equipped for real, so there
    # was no way to look at the body. The tab means the opposite thing in that
    # mode, and this is its caption (EditorUI's NoEquipTab/InactiveStateLabel).
    ("$FR_StateUnequipped", "No equipment"),
    # Physical equipment mode now turns the transmog off outside the editor
    # (OutfitSession::PhysicalEquipStandsDownLocked), so the tooltip has to say
    # so - otherwise "my styles stopped showing in the world" reads as a bug.
    ("$FR_Set_PhysicalEquipTip",
     "Add outfit items to inventory and equip physically (similar to Player "
     "Equipment Manager). Items are removed and replaced when changing "
     "outfits. The transmog is off in this mode: what renders is the gear "
     "really on the character, so a piece you take off by hand comes off", True),
    # Same change, one card away: the onboarding card named the first tab
    # "Base gear" and said it was what the character is really wearing. In
    # physical equipment mode that tab is now empty on purpose, so the card
    # would name a control that is not on screen.
    ("$FR_Tut_Outfits1",
     "The tabs along the top are your saved outfits, and the + at the end "
     "makes a new one. The first tab is not an outfit. It is what this "
     "character is really wearing (with physical equipment mode on, nothing), "
     "and you cannot edit it.", True),
    # ---- the physical swap's delay (2026-10-21) ----
    # The swap became deferred so closing the panel stops freezing. The wait is
    # the player-facing half of that trade, so it gets a name and a sentence
    # rather than a number buried in the INI.
    ("$FR_Set_PhysicalEquipDelay", "Equip delay (seconds)"),
    ("$FR_Set_PhysicalEquipDelayTip",
     "How long the swap waits after the panel closes before the first piece "
     "moves. The rest follow one every 0.1 s, so the close itself never "
     "freezes"),
]


def main(path):
    with io.open(path, "r", encoding="utf-16", newline="") as f:
        text = f.read()
    lines = text.split("\r\n")
    index = {}
    for i, line in enumerate(lines):
        if "\t" in line:
            index[line.split("\t", 1)[0]] = i

    added, changed, kept = [], [], []
    for entry in KEYS:
        key, value = entry[0], entry[1]
        may_update = len(entry) > 2 and entry[2]
        row = key + "\t" + value
        if key in index:
            if lines[index[key]] == row:
                continue
            if not may_update:
                # Present with different text and this entry did not ask to
                # change it. The FILE wins, and it says so out loud, because
                # silence here is how a corrected string gets reverted.
                kept.append(key)
                continue
            lines[index[key]] = row
            changed.append(key)
            continue
        while lines and lines[-1] == "":
            lines.pop()
        lines.append(row)
        added.append(key)

    text = "\r\n".join(lines)
    if not text.endswith("\r\n"):
        text += "\r\n"
    with io.open(path, "w", encoding="utf-16", newline="") as f:
        f.write(text)
    print("added   %d: %s" % (len(added), ", ".join(added) or "none"))
    print("updated %d: %s" % (len(changed), ", ".join(changed) or "none"))
    if kept:
        print("LEFT ALONE (file differs, entry did not ask to update): %s"
              % ", ".join(kept))
    total = len([l for l in text.split("\r\n") if "\t" in l])
    print("total keys now: %d" % total)


if __name__ == "__main__":
    main(sys.argv[1])
