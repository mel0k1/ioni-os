#!/usr/bin/env python3
import os
import struct
import sys

SECTOR = 512
INODE_SIZE = 64
INODE_MAX = 256
DIRENT_SIZE = 32
NAME_MAX = 27

MAGIC = b"IONIFS01"

INO_ROOT = 1


def w32(buf, off, val):
    struct.pack_into("<I", buf, off, val)


class Builder:
    def __init__(self, total_sectors):
        self.total_sectors = total_sectors
        self.image = bytearray(total_sectors * SECTOR)
        self.next_lba = 1
        self.inodes = []
        self.data_end = 0

    def alloc(self, sectors):
        lba = self.next_lba
        self.next_lba += sectors
        if self.next_lba > self.total_sectors:
            raise RuntimeError("image overflow")
        return lba

    def add_inode(self, name, itype, parent, size):
        ino = len(self.inodes) + 1
        if ino > INODE_MAX:
            raise RuntimeError("inode overflow")
        raw = bytearray(INODE_SIZE)
        bname = name.encode("utf-8")[:NAME_MAX]
        raw[0:4] = struct.pack("<I", ino)
        raw[4:8] = struct.pack("<I", itype)
        raw[8:12] = struct.pack("<I", size)
        raw[12:16] = struct.pack("<I", parent)
        raw[16:16 + len(bname)] = bname
        self.inodes.append({"ino": ino, "name": name, "type": itype,
                            "parent": parent, "size": size, "raw": raw,
                            "data_lba": 0, "children": []})
        return self.inodes[ino - 1]

    def write_data(self, node, data):
        lba = self.alloc((len(data) + SECTOR - 1) // SECTOR)
        off = lba * SECTOR
        self.image[off:off + len(data)] = data
        node["data_lba"] = lba

    def build_dir_data(self, node):
        out = bytearray()
        for child in node["children"]:
            e = bytearray(DIRENT_SIZE)
            e[0:4] = struct.pack("<I", child["ino"])
            nm = child["name"].encode("utf-8")[:NAME_MAX]
            e[4] = len(nm)
            e[5:5 + len(nm)] = nm
            out += e
        return bytes(out)

    def emit(self, src):
        root = self.add_inode("/", 1, INO_ROOT, 0)
        stack = [(src, root)]
        while stack:
            path, node = stack.pop()
            if node["type"] == 1:
                for entry in sorted(os.listdir(path)):
                    full = os.path.join(path, entry)
                    if os.path.isdir(full):
                        child = self.add_inode(entry, 1, node["ino"], 0)
                        node["children"].append(child)
                        stack.append((full, child))
                    elif os.path.isfile(full):
                        with open(full, "rb") as f:
                            data = f.read()
                        child = self.add_inode(entry, 2, node["ino"], len(data))
                        node["children"].append(child)
                        self.write_data(child, data)
            if node["type"] == 1:
                node["size"] = len(node["children"]) * DIRENT_SIZE

        root["data_lba"] = self.alloc((root["size"] + SECTOR - 1) // SECTOR)
        self.image[root["data_lba"] * SECTOR:
                   root["data_lba"] * SECTOR + root["size"]] = self.build_dir_data(root)
        for node in self.inodes:
            if node["type"] == 1 and node is not root:
                node["data_lba"] = self.alloc((node["size"] + SECTOR - 1) // SECTOR)
                off = node["data_lba"] * SECTOR
                self.image[off:off + node["size"]] = self.build_dir_data(node)

        inode_lba = self.alloc((INODE_SIZE * len(self.inodes) + SECTOR - 1) // SECTOR)
        off = inode_lba * SECTOR
        for i, node in enumerate(self.inodes):
            raw = node["raw"]
            struct.pack_into("<I", raw, 8, node["size"])
            struct.pack_into("<I", raw, 44, node["data_lba"])
            self.image[off + i * INODE_SIZE: off + (i + 1) * INODE_SIZE] = raw

        sb = bytearray(SECTOR)
        sb[0:8] = MAGIC
        struct.pack_into("<I", sb, 8, self.total_sectors)
        struct.pack_into("<I", sb, 12, inode_lba)
        struct.pack_into("<I", sb, 16, len(self.inodes))
        struct.pack_into("<I", sb, 20, INO_ROOT)
        self.image[0:SECTOR] = sb


def main():
    src, out = sys.argv[1], sys.argv[2]
    size_mib = int(sys.argv[3]) if len(sys.argv) > 3 else 64
    b = Builder(size_mib * 1024 * 1024 // SECTOR)
    b.emit(src)
    with open(out, "wb") as f:
        f.write(b.image)
    print("mkionifs: %s (%d nodes, %d sectors used of %d)" %
          (out, len(b.inodes), b.next_lba, b.total_sectors))


if __name__ == "__main__":
    main()
