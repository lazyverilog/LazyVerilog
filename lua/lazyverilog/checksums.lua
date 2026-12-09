--- Release binary checksum lock file.
---
--- This file is intentionally committed to the plugin instead of downloaded at
--- install time.  The installer treats these SHA-256 values as the known-good
--- list for release assets and refuses to install a binary when the version or
--- platform is missing.
---
--- Release maintainers update this file before creating a release tag:
---
---   1. Build the exact release binaries.
---   2. Compute each binary's SHA-256 digest.
---   3. Add the digests under the release version below.
---   4. Tag the commit that contains both version.lua and these checksums.
---
--- Keep the shape simple because .github/workflows/release.yml validates the
--- built artifacts against this module before uploading them to a release.

return {
	["v2.3.2"] = {
		["linux-x64"] = "0f40fa022722b7b92f15e4d12bc701e59501fdb01a03c8ecf0c7b9281c23b4df",
		["linux-arm64"] = "f8337c81c997001bcb70c2f318725f1252dcab5e58ccac2e82e34fef613c23d1",
		["linux-x64-static"] = "d5822b82b11b4f9ebb28e0548b048c5ab4371e7926afc311966b57511012ab3f",
		["linux-arm64-static"] = "9c1d1c9984da864a21fa45224a727a6583a9f594c48a6aba1ba93b1487bc2013",
		["darwin-x64"] = "d02e8d4429c61078c24c34baa3cc22eee25cb0a9bbd5f56ad5c2688b77dcc983",
		["darwin-arm64"] = "da91ccb5d5719b905b48af53678a02448acb2d64c4e27273d66a41f8340e965c",
		["windows-x64"] = "9443799adf06ce8b6eb6961f5d3109ce8291c932704e60862ad532255da28d51",
	},

	["v2.3.1"] = {
		["linux-x64"] = "ed1b45f173793cdc0d351bff4190bc63032ce65c5e033bf29dc1caeb90b6d4e4",
		["linux-arm64"] = "f6f0dd07acc8b51ce17ca35652c86bf4714ce8325316a8fb20c3bcd68e9a8a70",
		["linux-x64-static"] = "fe2db6eba26c2c684c4db4db97a0a68373166d8290bc7736d4a4f6bb1cbad1f1",
		["linux-arm64-static"] = "c01cbed0297aaab9a9b36ef96779a81f532d2d23e3de50331dbaa47521372f80",
		["darwin-x64"] = "679f4a2de371700ca54abd9b695270cf51cd36163522b06111444ec95292f28e",
		["darwin-arm64"] = "6d3b0e19a85fdea7f956fe80786bee168505c253f634a10785948e9417403aff",
		["windows-x64"] = "dd33efea504b282a61464dbd205a4b493dcf7ba21ff1ef6687976d997fbe1b80",
	},

	["v2.3.0"] = {
		["linux-x64"] = "627c8fdfef0880224a71a7a4717e8a37dcb3676e093738ef13427e8dea50313f",
		["linux-arm64"] = "776480c25c9f9645bd1ab07219539f625272e891432120e186fdb3eb2e2cfd87",
		["linux-x64-static"] = "fe2db6eba26c2c684c4db4db97a0a68373166d8290bc7736d4a4f6bb1cbad1f1",
		["linux-arm64-static"] = "c01cbed0297aaab9a9b36ef96779a81f532d2d23e3de50331dbaa47521372f80",
		["darwin-x64"] = "e31d0cef225cb746a9164829fb020f3a6cbf102051b2c7888aa38d2753006340",
		["darwin-arm64"] = "1f6c8ad9c6325a9bd9777ed1d78f5a1589a289b3f4d6746444d4df88287350cf",
		["windows-x64"] = "c7e757fc40cc76547c2b39737ca90597d6e39cfbbdcdda4891ff6a7d18fef188",
	},

	["v2.2.1"] = {
		["linux-x64"] = "48451855dfee48b1c77b7a7d746fbeee98a7b53dda6a6f2e806e491d46b0e4c6",
		["linux-arm64"] = "93bace6ae9c03f5cebf3a55bf8f5014b7cd4a8250b9f020348b36f8b2da3486c",
		["linux-x64-static"] = "58575272124e571193a3c17cd864c3f90840611133e102186e6bfd64afb752f7",
		["linux-arm64-static"] = "1f5ee155505b1cfac7a91b14628ac217625909ad813c79ef3a87e6675e67a843",
		["darwin-x64"] = "c95624235fadeac24cfb84f4f8401850d50b7e72cb2c03e2688f22f5e74a166e",
		["darwin-arm64"] = "81e6eb6f6d7600c076b5584a6762035962348d2fa605f2bcace591258e645c9f",
		["windows-x64"] = "31a8ff05d5eefafa86b88cbd5866686b0514393068c4e47fb56164dba0aae5ed",
	},

	["v2.2.0"] = {
		["linux-x64"] = "69b812e6906a09797e16aa6015a72c84cadd6847b41f5c6da0201433a0de7dba",
		["linux-arm64"] = "44e5bee11e40782d0a30baf017526f82b77dc3e38d113715fad19e8fc2b7b699",
		["linux-x64-static"] = "3ecd8a6248943bf2131d7848799b58c67bc17718555f79c5fcfdeb5765f4f8b3",
		["linux-arm64-static"] = "5c956081b98206da7a74cf230dc8c1ee116a1868a3bfeb2d2bbec8ad63d79e95",
		["darwin-x64"] = "298ef519b25cf8f04dff40b01d9b6fcf3956a43c7f8864bb2e5f9bad995d2401",
		["darwin-arm64"] = "b65e3676c0e066574bd73223fa14b5019e514f92482367c5ca16131fdc3e1afa",
		["windows-x64"] = "46c076d6359438d9831bf4ac3f98f56203a3486e8beb474ab8fa398977d3763b",
	},

	["v2.1.2"] = {
		["linux-x64"] = "1080578ba542dfba19ea9574e0bcd14611d7e04f4d1bb4ef820bca93a7f581d3",
		["linux-arm64"] = "aec446fcb233ffc8ea9e26622fab461b239e0c6c335e9eda355cd92a1e7414c3",
		["linux-x64-static"] = "a6ef081ea1577e8f8aaea527d2742ab81713cae9bd96e1dd6d74a7a6ee9cd564",
		["linux-arm64-static"] = "f6f6bb508f610141781760ae5a334eb671be6cec3d8a474c63c41b5304b1cd62",
		["darwin-x64"] = "32e08f44f509b4e1df39659bdd92b09ba430291c33cfaa5f6d774c601cf5c9d1",
		["darwin-arm64"] = "69cc480add3f5031ec088bce6734d2993757fee96a9fcb4e0466bb5fde0e25f2",
		["windows-x64"] = "f7c56758d788487d960ca698c22357be4cedf63931ee9da75d7a6b8e8b2c557e",
	},

	["v2.1.1"] = {
		["linux-x64"] = "2ab9ec51e5e9b63ac322c176545e4734c0e6760f14d00e6adc5579269a2484b7",
		["linux-arm64"] = "84a225f5d29e1d0eae95f58eb28e2d2ca4a543ee31d7ab74d61e247ba18e93ce",
		["linux-x64-static"] = "9ffffa803fcbdebff781fbd7e23b662fef13eb398b54ea6ded022f61b0045d27",
		["linux-arm64-static"] = "bb3546f9251f57bc4de9ccd8224cc96557027ee777e3e4afa3622ce850579331",
		["darwin-x64"] = "0b3d9fc48409a48bac5f3bf59939e34364ee7ddd53ac3b98e5fff9a312fd55de",
		["darwin-arm64"] = "d9aa9cb74807bdaba9bcbdd23e78f9eb56917d9c20e79c8d70d4053c0fd1e5e0",
		["windows-x64"] = "c80525b2bf311ac0c31f3bec9c12628ec1934f24134973179dbacffb4826899a",
	},

	["v2.1.0"] = {
		["linux-x64"] = "46aedf66e50d2dd36bd79cab559ffbc0fe3c44a63d9d5467cf8f0b5eea20ff3f",
		["linux-arm64"] = "8bc3cc8b21b3f38eb73d0db1013312fcfb0d9907e3dca1896810f1da6cf78385",
		["linux-x64-static"] = "93c6ecebf2983f82b567c99b1a8f4cc7722e3432be3fe872026aa96b91e1a3fb",
		["linux-arm64-static"] = "155460b52f99db5fca359942d6b635780df0562f620086e9634f4c5e9be01216",
		["darwin-x64"] = "c57bb8345d4e2092d82158e1e28a2f95d731c544bc5041cfd39c6c2dc2727f7d",
		["darwin-arm64"] = "95eca7d58daeb170c7570f97781501d828560b3f6589c7d532b4a41ea125f398",
		["windows-x64"] = "fadde16481954774aab8b3883ad6570ff9befac959fc7514f757cf9ea1c47f07",
	},

	["v2.0.1"] = {
		["linux-x64"] = "03eb0dbdc9d63ffa1b44e501b59b0ded25697e30589e1a23a6dea06160824acf",
		["linux-arm64"] = "61b5bde8e02cf66b6975eb20361c29b618e1bcfcd31d0f442d51c4e92f838aa3",
		["linux-x64-static"] = "90edbb9f2eab49d7c1144ff12c673ab4b464fe35bc9c5b121792e24c8dd95f52",
		["linux-arm64-static"] = "c5a0b4c3c43e20f9c007b28d611d16d9c1969e202ec4b2ad3667488e1c97f9e8",
		["darwin-x64"] = "5a90eb404847e1af559f3608cfe590a565e964c8246d8cab2fbb8230047acd72",
		["darwin-arm64"] = "0db2c8707522aeff842e2511ebd17ed6f7fcb64beda7f19d34c48b136735229d",
		["windows-x64"] = "b3f9fb25234492630198f2a265ef48ac6f8a639e41ec0cda1fcbad2436b3fb55",
	},

	["v2.0.0"] = {
		["linux-x64"] = "f857f41ef8211a5037570eedb3b244334b8d4ff306b60425e7d0f1efbc435fbe",
		["linux-arm64"] = "c25df999b3c096b63548c6db8fec8bd650e12cc737e6f69854a7fa1ec6649925",
		["linux-x64-static"] = "3531cb75e9020dca0668bc2ccd5784b819bd90731ef178063fa36c80eb3c29bd",
		["linux-arm64-static"] = "05cdd12da409e5a552fd82eb8d1271a347dea01c850f60e6c0e74aaca7162074",
		["darwin-x64"] = "7b1ed72bd6d3590a4f83c9e11fe9e200c7cecbbaee77124cba3ae9436a31af7c",
		["darwin-arm64"] = "dd59c007e0860824768e70434c15d581309c21303adee2a8c7f0a6a12a45f8ec",
		["windows-x64"] = "83cb638ac4c438059c0802e9a1af480ebdf1c93d7d5a242bbde4ad673ad2c061",
	},

	["v1.3.6"] = {
		["linux-x64"] = "e0129ad0c52d5f95db40fb9f9d94744487a0b81b0033c7b4f56a280cbfff1652",
		["linux-arm64"] = "e801e526a7886369f87f05c9a155927652b3693377e89d387bc58a251679d1ea",
		["linux-x64-static"] = "5b7a25b73ac36eeda0d5e29f2a199eedd0aefe4a3b645407c34ec3eb1f0d35b0",
		["linux-arm64-static"] = "119c3131741922f4487e8c064dbd3bfe95a79465de805ff5cf50c87c1a9f16d7",
		["darwin-x64"] = "de4b7a6cbd4899a2aa991c082624527d8663b7359b6fc430a5cb62ec86404994",
		["darwin-arm64"] = "6ec5122aa2c9b2804ef3f355b277a4f7400598386f3fda8c55cfa7a7b4dba3c6",
		["windows-x64"] = "69fb2108cf9920a0e679a0dcad856aece870ff55cd193c8b77b6c5571aff161a",
	},

	["v1.3.5"] = {
		["linux-x64"] = "110d79700c25aad0c2dd980ca7d60a186af240d61498d3cd17606bdeefe99bfa",
		["linux-arm64"] = "b683887de8178e3ea95389ba8961d2c535ce9ae62215d63da09950e9cc433dda",
		["linux-x64-static"] = "7c2b35b9662e13a7a33006583c4370f12045108f847168cc9ea31eb59371c3a6",
		["linux-arm64-static"] = "cf6815a51c6277814b91289199c273af509cb087f1edca229c54b8c1bbcc037d",
		["darwin-x64"] = "8084c0456b238c3d975cbc0e747fde900082aef3e7f84c1707b6a76a5c51e44d",
		["darwin-arm64"] = "1918ae3295da79fe5603f2d280522ee470c79c8d9398a8e5a4bedea123814f7f",
		["windows-x64"] = "a294c6cb4ba80e4f228e775bacd518558f190b85069506baf72f838608f39703",
	},

	["v1.3.4"] = {
		["linux-x64"] = "30b290c4eb050793ea2e2368741319eeff8fd5ca08feb515768d9a6fb4aa74a4",
		["linux-arm64"] = "1dca824c5a0691550c6ed49954307bf85acd59915eb021634eb24415d9dac8a6",
		["linux-x64-static"] = "01b81cd4f41ac4060a47b9e5282a3ef6519cbc86c34cabba059529af603eb5ff",
		["linux-arm64-static"] = "0de7cc8c31342cf221992544fdfe1aaec9a1c981375a289a4c6c4add3be03f0f",
		["darwin-x64"] = "50fbb988b65d0b6f1a5546f64649e44db0805e72eeded3cce6f127f0d96bf7c9",
		["darwin-arm64"] = "14fd36f5ac4997cafa1a3711079415895a66cee3883afbccf90234b97b10f09a",
		["windows-x64"] = "b7885be0362a24fb1b54b5402dc7d640456467106f1f6ce752c61c5562c2edc0",
	},

	["v1.3.3"] = {
		["linux-x64"] = "59aa0060ea92a89a7f3e072e037dc3d2ef8d62ca08ac2f38c5d0bd7b1f77bf1c",
		["linux-arm64"] = "584fd07bae69088bb23ada8453bfed31bdc515402996dad0dbc9bf85902c72c4",
		["linux-x64-static"] = "21c67369ccc77a1ad7427c14bc4cdb2076733f5901b17b77f7e417ac08eeb5ab",
		["linux-arm64-static"] = "d344025442b7f708fce95108a1c523e3fa6d72d7bdb900d750dce40254499d95",
		["darwin-x64"] = "63e04afb3bf4d0b19510f3571194b51048ac83f1c0fddca350cf23d768972040",
		["darwin-arm64"] = "b4327379795cfd57f8fd953fdfba0457988dced712cbd19c7ed278a606b1ac7d",
		["windows-x64"] = "c29b3337f4d5c13ae9f2d2199f6ccc006472b51250159a2d51fd6c099e6fc44c",
	},

	["v1.3.2"] = {
		["linux-x64"] = "b0a62f6a81c4304eed526529ec6e2d8191a7d2a88ca49cc7fe5e3b45bb4fe430",
		["linux-arm64"] = "ba6352166b072e11c569f3b866629e59c00a1914dbff238c4ebe0a78471ea7f2",
		["linux-x64-static"] = "1328f9282effcd6af3ac7f6e5cb2227b0369036e4490e015cd5d808244f39109",
		["linux-arm64-static"] = "281ab000359b8fd41ee9cd67e21a76e3f2e576ed145226f830361fa9b72036f8",
		["darwin-x64"] = "8ea3887ac0d2826e70e7ac325f69d19b4b59b31a2e7895ce2006ec316abee26e",
		["darwin-arm64"] = "2bd744ad14d61b8baa881908504cc1b6c425cc1aa5201b273ec9fe20e357e905",
		["windows-x64"] = "61523b1c73d8098cd6f2f53cc1e6d28abb2abc4605bbc9b4a83761f0b5a128ad",
	},

	["v1.3.1"] = {
		["linux-x64"] = "5e30850e8dce625fc89cafe17d2ff2257e77398e28475d1d9343dd14d54004d7",
		["linux-arm64"] = "1408681a2ccbb79bd7caa195f384ec9c657ba279fdb1ef8532732f30cdd2a303",
		["linux-x64-static"] = "bb55ae37a04c74b183311cd2c0f768c9f125cc5d12b13b62d9da4fbc21456456",
		["linux-arm64-static"] = "50a4651c118ca38aeacdfa43cc690bcb15bd725d4c2659c4d661a677163ace92",
		["darwin-x64"] = "acb002a46807995ec460fdc61fe758d504fd5c0377538efe6dbac7016ae0d062",
		["darwin-arm64"] = "6b24258afe8e18f5ef2a2f23ad236a887dc3333e7ead69c8f51b90693ca08df2",
		["windows-x64"] = "b34e63c84f448d5f7a176ca218c1e9ba3afcfc2b09ab9136b2518c3cde0ce8de",
	},

	["v1.3.0"] = {
		["linux-x64"] = "210b399f0f29d9063420685d086cca80b173d6ad515d3a62cd76a773b82eeb2c",
		["linux-arm64"] = "4c61fdd8971f27487932a80cdaf7eaf34bbf9129a00b1d79493d924aa549cb4f",
		["linux-x64-static"] = "f327ac3a3f6d2d0ecbcc4376a0ae5cecad581ebe365089b1e7c0ab9dd790f2c8",
		["linux-arm64-static"] = "5dc52d2fa19c3238165a860065830d7bdf0dbc76acb2220871476ca6f858845d",
		["darwin-x64"] = "ee5db641d2f4a2f62312615126c31dac436a5b59d1933b4be21b082df8274cd0",
		["darwin-arm64"] = "ba82a9f7c92cd0ed7674d5cbce4f67012c06be45315cf2e2e0bb7c0942ccd742",
		["windows-x64"] = "ec497842fce77313537098f26e5cb780bc76d0fb70c636e888da73b279a6e5e4",
	},

	["v1.2.9"] = {
		["linux-x64"] = "19b51bda218ee9677cb5161c42054e8253256f11cf78f23ca48ede027a6b376b",
		["linux-arm64"] = "2aa4d0e8f9ab379a49a61b69c1d7fe953d90a165bd4d38ea9523f73978873122",
		["linux-x64-static"] = "9c0a80cf19a505f0f0b4b34b54d7cd1492022f3df1908fb85c415863616725f3",
		["linux-arm64-static"] = "33bc5530a6690799cdf7abb626f0853b69da549af2e5a01394021f8f62721c9f",
		["darwin-x64"] = "cff87d19c6f37486873023c6ec67b4b57c1e6eec794231ba15d2cadfb91a0f45",
		["darwin-arm64"] = "89bb7bb09bd752e75682d09a4cd3fc017ef2f076c8ed5b00d68ca5cee897119a",
		["windows-x64"] = "3c94ecbe9b6436a7062263adbded0676deda54103fe1942cb00ea2f6a86e1830",
	},

	["v1.2.8"] = {
		["linux-x64"] = "4f2b4184779e5de4ea9e1ab8bcdeab52f6eed39574cf7015e6bb25f142511a5b",
		["linux-arm64"] = "476017d148a47486af0e39db92c1b8b508683d4747b8e322d1d3b002b23f3355",
		["linux-x64-static"] = "54dc40bbee26850b8ff762fe3550d429847f820b3bef8fd17b7dd58c8e200e0a",
		["linux-arm64-static"] = "7456c1559c76826ccdcaab172bf6398dab9f9d3f010d01cd820b3fb4d7f7303e",
		["darwin-x64"] = "6b6a6f641ba723fa3505dc095cdae24aa336a988fb5ff36e512677a3874f3131",
		["darwin-arm64"] = "ec801b4bbdcc6fafcea77498db8e46a1d2db29a7a8c22d5806efd1cfb1a1ae75",
	},

	["v1.2.6"] = {
		["linux-x64"] = "ae1731fb4c64c4e8fc306990ae263e04715b314e69e6dbf61155c70085b72e6f",
		["linux-arm64"] = "99dc1d1cf848fc39a7c48b055ae3469d25cdf1210457524bc1d49bf6ac8a831c",
		["linux-x64-static"] = "03db81a70f3744d3947bff2574813c4ea227c11156760c39db7e332689b21aba",
		["linux-arm64-static"] = "a78418aebb74258cfe5ba4e9e6e84aca407cfe449043de96cc510b1995a45cbb",
		["darwin-x64"] = "139fa054771896a563624813e05cbdbe198042517e70023d768289a6197d2838",
		["darwin-arm64"] = "c69945cd9441180f97598cebaae82906668b4ac8173d544efa88a78fc9658e5e",
	},

	["v1.2.5"] = {
		["linux-x64"] = "77e3403cebb2b9b7addba417c19e9c356f42bd14dbef929ae35dd3f164caced1",
		["linux-arm64"] = "afdca092914e57e0527d3af1b256f824c5d7e4ad5b48e7c95dfc6c05c986367a",
		["linux-x64-static"] = "a14caeca22fbfc673d6c341be2c785fc2b2cdfc51ddb8c249ce14dbd216edaa0",
		["linux-arm64-static"] = "41f9456c0bd0743f71e917661ff5e42b0b5381a5f00fa15e366b3965b9b883f7",
		["darwin-x64"] = "a75a2b0455580b069a3c0adcc18888ed3e7cbe92239a708e98824a03a7a61763",
		["darwin-arm64"] = "923c85f70a1bda3ddfd1fe9b369a9dae13b869cab3814fa0cfee064f20336d86",
	},

	-- Add the next release as another ["vX.Y.Z"] table with the same platform
	-- keys used above.
}
