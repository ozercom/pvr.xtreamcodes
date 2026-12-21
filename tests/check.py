from pathlib import Path
from zipfile import ZipFile
from xml.etree import ElementTree as ET
import sys

source = Path("src/addon.cpp").read_text()
forced = source.split("PVR_ERROR GetEPGForChannel",1)[1].split("void TriggerKodiRefresh",1)[0]
assert all(k not in forced for k in ["Fetch", "CURL", "EnsureLoaded", "ReadFile", "sleep", "wait(", "m_mutex"])
assert "SetSupportsAsyncEPGTransfer(true)" in source and "SetSupportsEPG(true)" in source
assert "TriggerEpgUpdate(" not in source
assert source.count("xtream::FetchGuide(") == 1
assert source.count("xtream::CheckGuideApi(") == 1
settings = ET.parse("pvr.xtreamcodes/resources/settings.xml")
for option, value in [("epg_enabled","false"),("epg_tr_only","true")]:
    assert settings.findtext(".//setting[@id='%s']/default" % option) == value
if len(sys.argv) > 1:
    with ZipFile(sys.argv[1]) as z:
        assert not z.testzip()
        assert all(p.startswith("pvr.xtreamcodes/") and not p.endswith(".apk") for p in z.namelist())
        root = ET.fromstring(z.read("pvr.xtreamcodes/addon.xml"))
        assert root.attrib["version"] == "1.2.0"
        assert root.find('requires/import').attrib["version"] == "8.3.0"
        so = root.find('extension').attrib["library_android"]
        data = z.read("pvr.xtreamcodes/"+so)
        assert data[:6] == b"\x7fELF\x01\x01" and data[18:20] == b"\x28\x00"
        assert b"xmltv.php" in data
        assert "pvr.xtreamcodes/EXPAT-LICENSE.txt" in z.namelist()
        print("PASS: ZIP CRC, addon 1.2.0, PVR 8.3.0, ELF32 ARM")
