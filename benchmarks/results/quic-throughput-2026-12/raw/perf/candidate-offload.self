# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 650  of event 'cycles:P'
# Event count (approx.): 879329801
#
# Overhead  Command          Shared Object         Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ....................  .......................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     5.32%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_ghash_6x
     4.35%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSRETQ_unsafe_stack
     3.41%  pace_quic_trans  pace_quic_transport   [.] read_checked(read_checked(pace::quic::native::stream&, unsigned long, char)::_Z12read_checkedRN4pace4quic6native6streamEmc.Frame*) [clone .actor]
     3.12%  pace_quic_trans  [kernel.kallsyms]     [k] rep_movs_alternative
     2.20%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64
     1.88%  pace_quic_trans  pace_quic_transport   [.] bool pace::quic::native::connection_state::send_packet<false>(pace::quic::wire::kind, std::span<unsigned char const, 18446744073709551615ul>, std::shared_ptr<pace::quic::native::transmission>, pace::quic::native::path_view const*, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::packet_probe, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >)
     1.73%  pace_quic_trans  pace_quic_transport   [.] inc_128
     1.24%  pace_quic_trans  pace_quic_transport   [.] evp_cipher_init_internal
     1.10%  pace_quic_trans  [kernel.kallsyms]     [k] memset_orig
     1.09%  pace_quic_trans  pace_quic_transport   [.] ossl_param_construct
     1.07%  pace_quic_trans  libc.so.6             [.] malloc
     0.79%  pace_quic_trans  pace_quic_transport   [.] aesni_set_encrypt_key
     0.79%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::engine::send(pace::udp::endpoint, std::vector<unsigned char, std::allocator<unsigned char> >, pace::quic::native::socket_binding const*, bool, bool, std::weak_ptr<pace::quic::native::connection_state>, unsigned int, pace::udp::packet_info const*, bool)
     0.78%  pace_quic_trans  pace_quic_transport   [.] aesni_ecb_encrypt
     0.78%  pace_quic_trans  pace_quic_transport   [.] aesni_ctr32_encrypt_blocks
     0.78%  pace_quic_trans  [vdso]                [.] 0x000000000000092e
     0.78%  pace_quic_trans  libc.so.6             [.] cfree
     0.78%  pace_quic_trans  [kernel.kallsyms]     [k] syscall_return_via_sysret
     0.63%  pace_quic_trans  pace_quic_transport   [.] aesni_encrypt
     0.63%  pace_quic_trans  pace_quic_transport   [.] pace::udp::batch_access::try_receive(pace::udp::socket&, std::span<pace::udp::batch_input, 18446744073709551615ul>)
     0.63%  pace_quic_trans  libc.so.6             [.] 0x000000000016b682
     0.63%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_irqsave
     0.63%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::send_stream(pace::quic::native::stream_buffer&, std::span<unsigned char const, 18446744073709551615ul>, bool, pace::quic::wire::kind)
     0.63%  pace_quic_trans  [kernel.kallsyms]     [k] __check_object_size
     0.62%  pace_quic_trans  pace_quic_transport   [.] EVP_EncryptUpdate
     0.62%  pace_quic_trans  [kernel.kallsyms]     [k] __check_heap_object
     0.61%  pace_quic_trans  pace_quic_transport   [.] pace::udp::batch_access::try_send(pace::udp::socket&, std::span<pace::udp::batch_output const, 18446744073709551615ul>, bool)
     0.61%  pace_quic_trans  [kernel.kallsyms]     [k] enqueue_to_backlog
     0.60%  pace_quic_trans  [kernel.kallsyms]     [k] __raw_callee_save___pv_queued_spin_unlock
     0.47%  pace_quic_trans  pace_quic_transport   [.] gcm_init
     0.47%  pace_quic_trans  pace_quic_transport   [.] pace::crypto::aead::seal(std::span<unsigned char const, 12ul>, std::span<unsigned char const, 18446744073709551615ul>, std::span<unsigned char, 18446744073709551615ul>)
     0.47%  pace_quic_trans  [kernel.kallsyms]     [k] fdget
     0.47%  pace_quic_trans  [kernel.kallsyms]     [k] do_syscall_64
     0.47%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_decrypt_ctr32
     0.47%  pace_quic_trans  pace_quic_transport   [.] gcm_ghash_avx
     0.47%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::stopped() const
     0.47%  pace_quic_trans  [kernel.kallsyms]     [k] put_cmsg
     0.47%  pace_quic_trans  [kernel.kallsyms]     [k] udp_sendmsg
     0.47%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::(anonymous namespace)::send_packets(pace::quic::native::(anonymous namespace)::send_packets(std::shared_ptr<pace::quic::native::engine>)::_ZN4pace4quic6native12_GLOBAL__N_112send_packetsESt10shared_ptrINS1_6engineEE.Frame*) [clone .actor]
     0.47%  pace_quic_trans  libc.so.6             [.] 0x00000000000a18cc
     0.47%  pace_quic_trans  pace_quic_transport   [.] ossl_param_find_pidx
     0.47%  pace_quic_trans  pace_quic_transport   [.] _aesni_encrypt3
     0.47%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::bundle(pace::quic::native::packet_space const&, unsigned long) const
     0.47%  pace_quic_trans  [kernel.kallsyms]     [k] __local_bh_enable_ip
     0.47%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6c3
     0.47%  pace_quic_trans  pace_quic_transport   [.] ossl_cipher_generic_block_update
     0.47%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64_after_hwframe
     0.47%  pace_quic_trans  pace_quic_transport   [.] EVP_CIPHER_CTX_ctrl
     0.46%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::receive<false>(pace::quic::wire::header const&, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::path_view)
     0.46%  pace_quic_trans  pace_quic_transport   [.] asn1_item_embed_d2i
     0.46%  pace_quic_trans  libc.so.6             [.] 0x00000000000a1b75
     0.46%  pace_quic_trans  pace_quic_transport   [.] cipher_hw_aesni_ecb
     0.46%  pace_quic_trans  pace_quic_transport   [.] mem_gets
     0.45%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::run_loop()
     0.45%  pace_quic_trans  [kernel.kallsyms]     [k] __netif_receive_skb_core.constprop.0
     0.45%  pace_quic_trans  libc.so.6             [.] pthread_rwlock_rdlock
     0.44%  pace_quic_trans  pace_quic_transport   [.] cipher_generic_init_internal
     0.43%  pace_quic_trans  pace_quic_transport   [.] ossl_fnv1a_hash
     0.32%  pace_quic_trans  libc.so.6             [.] 0x000000000009eb1d
     0.32%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::connection_state::timeout<false>()
     0.32%  pace_quic_trans  pace_quic_transport   [.] _aesni_ctr32_6x
     0.32%  pace_quic_trans  [kernel.kallsyms]     [k] udp_poll
     0.32%  pace_quic_trans  [kernel.kallsyms]     [k] __ip_append_data
     0.32%  pace_quic_trans  pace_quic_transport   [.] ossl_gcm_aad_update
     0.32%  pace_quic_trans  pace_quic_transport   [.] void pace::quic::native::engine::receive<false>(pace::quic::native::socket_binding const&, pace::udp::endpoint const&, std::span<unsigned char const, 18446744073709551615ul>, unsigned int, pace::udp::packet_info const*)
     0.32%  pace_quic_trans  [vdso]                [.] __vdso_clock_gettime
     0.32%  pace_quic_trans  [kernel.kallsyms]     [k] do_softirq.part.0
     0.32%  pace_quic_trans  pace_quic_transport   [.] EVP_DecryptUpdate
     0.32%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::stream_frame(pace::quic::wire::frame const&, bool)
     0.32%  pace_quic_trans  pace_quic_transport   [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6be
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::protection::open(std::span<unsigned char const, 18446744073709551615ul>, unsigned long, unsigned long, unsigned int)
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] sock_kmalloc
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] __kmalloc_node_track_caller_noprof
     0.31%  pace_quic_trans  pace_quic_transport   [.] OSSL_PARAM_locate
     0.31%  pace_quic_trans  libc.so.6             [.] 0x00000000000a16bd
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] netif_rx_internal
     0.31%  pace_quic_trans  pace_quic_transport   [.] EVP_CipherInit_ex
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000016b500
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000016b743
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000016b71c
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] _raw_spin_lock_irq
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000005a270
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] sock_wfree
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::port::send(pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::port::send(std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint, bool, pace::udp::packet_info const*)::_ZZN4pace4quic13engine_access7factoryINS0_16default_policiesEZNS1_7factoryIS3_EENS0_6native14policy_factoryEvEUlvE_ZNS1_7factoryIS3_S7_EES6_T0_NSt11conditionalIX9is_same_vINT_9packet_ioENS0_2io8injectedEEESt8optionalISE_EDnE4typeEEUlvE_EES6_S9_SI_T1_EN4port4sendESt4spanIKSt4byteLm18446744073709551615EENS_3udp8endpointEbPKNSQ_11packet_infoE.Frame*) [clone .actor]
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] __virt_addr_valid
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000009ede9
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] __srcu_read_lock
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] __sys_sendmmsg
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000016b50d
     0.31%  pace_quic_trans  libc.so.6             [.] 0x000000000016b6b4
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] __task_pid_nr_ns
     0.31%  pace_quic_trans  pace_quic_transport   [.] gcm_gmult_clmul
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::quic::wire::reader::varint()
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::assembler::pop()
     0.31%  pace_quic_trans  pace_quic_transport   [.] operator new(unsigned long)@plt
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] __udp4_lib_lookup
     0.31%  pace_quic_trans  pace_quic_transport   [.] evp_do_ciph_ctx_setparams
     0.31%  pace_quic_trans  pace_quic_transport   [.] CRYPTO_gcm128_setiv
     0.31%  pace_quic_trans  libc.so.6             [.] pthread_once
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] entry_SYSCALL_64_safe_stack
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::stream::write_all(pace::quic::native::stream::write_all(std::span<std::byte const, 18446744073709551615ul>)::_ZN4pace4quic6native6stream9write_allESt4spanIKSt4byteLm18446744073709551615EE.Frame*) [clone .actor]
     0.31%  pace_quic_trans  libstdc++.so.6.0.33   [.] std::_Rb_tree_decrement(std::_Rb_tree_node_base*)
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::quic::cc::window_controller::pacing_rate() const
     0.31%  pace_quic_trans  pace_quic_transport   [.] pace::promise_base::operator new(unsigned long)
     0.31%  pace_quic_trans  [kernel.kallsyms]     [k] apparmor_ip_postroute
     0.30%  pace_quic_trans  pace_quic_transport   [.] BN_num_bits_word
     0.29%  pace_quic_trans  pace_quic_transport   [.] pace::crypto::(anonymous namespace)::keep_pem_file(std::vector<std::unique_ptr<x509_st, void (*)(x509_st*)>, std::allocator<std::unique_ptr<x509_st, void (*)(x509_st*)> > >&, std::filesystem::__cxx11::path const&)
     0.29%  pace_quic_trans  pace_quic_transport   [.] pace::quic::native::connection_state::settle(std::shared_ptr<pace::quic::native::transmission> const&)


#
# (Tip: For a higher level overview, try: perf report --sort comm,dso)
#
