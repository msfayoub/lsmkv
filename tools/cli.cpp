// Interactive shell:  lsmkv_cli [--btree] <directory>
#include "lsmkv/btree/btree_db.hpp"
#include "lsmkv/db.hpp"

#include <iostream>
#include <sstream>

using namespace lsmkv;

int main(int argc, char** argv) {
	const bool btree = argc == 3 && std::string(argv[1]) == "--btree";
	if (argc != 2 && !btree) {
		std::cerr << "usage: lsmkv_cli [--btree] <directory>\n";
		return 2;
	}
	std::unique_ptr<DB>		 lsm;
	std::unique_ptr<BTreeDB> tree;
	if (Status s = btree ? BTreeDB::open(argv[2], &tree) : DB::open(argv[1], &lsm); !s.is_ok()) {
		std::cerr << s.message() << "\n";
		return 1;
	}
	KVStore& db = btree ? static_cast<KVStore&>(*tree) : *lsm;
	if (btree) {
		const auto& i = tree->recovery_info();
		std::cout << "recovery: " << i.analyzed << " log records analyzed, " << i.redone << " page changes redone, "
				  << i.undone << " operations undone\n";
	} else {
		std::cout << "recovery: " << lsm->recovery_info().records << " log records replayed, "
				  << lsm->recovery_info().bytes_dropped << " bytes dropped\n";
	}
	std::cout << "put <k> <v> | get <k> | del <k> | scan <lo> <hi> | exit";
	std::cout << (btree ? " | begin | commit | abort\n" : " | stats\n");

	std::string		line;
	BTreeDB::TxnId txn = 0; // 0: every command is its own transaction
	while (std::cout << (txn != 0 ? "txn> " : "> ") << std::flush && std::getline(std::cin, line)) {
		std::istringstream in(line);
		std::string		   cmd, k, v;
		in >> cmd >> k;
		std::getline(in >> std::ws, v);
		Status s;
		if (cmd == "exit")
			break;
		if (cmd == "put" && !k.empty()) {
			s = txn != 0 ? tree->put(txn, k, v) : db.put(k, v, {true});
		} else if (cmd == "del" && !k.empty()) {
			s = txn != 0 ? tree->del(txn, k) : db.del(k, {true});
		} else if (cmd == "get" && !k.empty()) {
			s = txn != 0 ? tree->get(txn, k, &v) : db.get(k, &v);
			if (s.is_ok())
				std::cout << v << "\n";
		} else if (cmd == "scan" && !v.empty()) {
			s = db.scan(k, v, [](auto key, auto val) {
				std::cout << key << " = " << val << "\n";
				return true;
			});
		} else if (btree && cmd == "begin" && txn == 0) {
			txn = tree->begin();
		} else if (txn != 0 && (cmd == "commit" || cmd == "abort")) {
			s	= cmd == "commit" ? tree->commit(txn, {true}) : tree->abort(txn);
			txn = 0;
		} else if (!btree && cmd == "stats") {
			std::cout << "files per level:";
			for (size_t n : lsm->files_per_level())
				std::cout << " " << n;
			std::cout << "\n";
		} else if (!cmd.empty()) {
			std::cout << "unknown or incomplete command\n";
		}
		if (!s.is_ok())
			std::cout << s.message() << "\n";
	}
	std::cout << "\n";
}
