# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 3K of event 'cycles'
# Event count (approx.): 8987125348
#
# Overhead  Shared Object  Symbol  IPC  [IPC Coverage]
# ........  ...................  .......................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................  ....................
#
1.98%  pace_external_peer  [.] bool pace::quic::native::connection_state::send_packet<false>(pace::quic::wire::kind, std::span<unsigned char const, 18446744073709551615ul>, std::shared_ptr<pace::quic::native::transmission>, pace::quic::native::path_view const*, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::packet_probe, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, std::optional<unsigned int>)  -  -
1.91%  pace_external_peer  [.] _aesni_ctr32_ghash_6x  -  -
1.90%  libc.so.6  [.] malloc  -  -
1.86%  libc.so.6  [.] cfree  -  -
1.71%  [kernel.kallsyms]  [k] rep_movs_alternative  -  -
1.45%  libc.so.6  [.] 0x000000000016c053  -  -
1.16%  [kernel.kallsyms]  [k] skb_defer_free_flush  -  -
1.09%  [kernel.kallsyms]  [k] memset_orig  -  -
1.02%  [kernel.kallsyms]  [k] skb_set_owner_w  -  -
0.97%  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)  -  -
0.96%  pace_external_peer  [.] pace::http3::wire::engine::write()  -  -
0.94%  pace_external_peer  [.] pace::http3::(anonymous namespace)::session::headers(void*, long, pace::http::header_map&&, bool)  -  -
0.91%  libstdc++.so.6.0.33  [.] std::_Rb_tree_increment(std::_Rb_tree_node_base*)  -  -
0.91%  pace_external_peer  [.] (anonymous namespace)::respond((anonymous namespace)::respond(pace::http::request)::_ZN12_GLOBAL__N_17respondEN4pace4http7requestE.Frame*) [clone .actor]  -  -
0.87%  pace_external_peer  [.] pace::http3::qpack::decode(std::basic_string_view<char, std::char_traits<char> >, pace::http3::qpack::prefix, unsigned long, unsigned long) const  -  -
0.86%  [kernel.kallsyms]  [k] udp_sendmsg  -  -
0.86%  [kernel.kallsyms]  [k] __udp_enqueue_schedule_skb  -  -
0.84%  pace_external_peer  [.] pace::udp::batch_access::try_send(pace::udp::socket&, std::span<pace::udp::batch_output const, 18446744073709551615ul>, bool)  -  -
0.83%  [kernel.kallsyms]  [k] _raw_spin_lock_irqsave  -  -
0.74%  libc.so.6  [.] 0x000000000009eb09  -  -
0.73%  pace_external_peer  [.] pace::quic::native::connection_state::send_stream(pace::quic::native::stream_buffer&, std::span<unsigned char const, 18446744073709551615ul>, bool, pace::quic::wire::kind)  -  -
0.73%  pace_external_peer  [.] pace::quic::native::connection_state::enqueue(pace::quic::wire::kind, std::vector<unsigned char, std::allocator<unsigned char> >, std::weak_ptr<pace::quic::native::stream_buffer>, unsigned long, bool, unsigned long)  -  -
0.70%  pace_external_peer  [.] pace::http3::wire::engine::advance(long, unsigned long)  -  -
0.69%  [kernel.kallsyms]  [k] __raw_callee_save___pv_queued_spin_unlock  -  -
0.68%  pace_external_peer  [.] pace::http3::wire::engine::blocked_input(long) const  -  -
0.68%  [kernel.kallsyms]  [k] entry_SYSRETQ_unsafe_stack  -  -
0.65%  [kernel.kallsyms]  [k] ip_finish_output2  -  -
0.63%  pace_external_peer  [.] void pace::quic::native::connection_state::flush<false>()  -  -
0.63%  [kernel.kallsyms]  [k] net_rx_action  -  -
0.63%  [kernel.kallsyms]  [k] _copy_from_user  -  -
0.63%  [kernel.kallsyms]  [k] __rcu_read_unlock  -  -
0.59%  pace_external_peer  [.] pace::http3::wire::engine::block(long, bool)  -  -
0.58%  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)  -  -
0.56%  pace_external_peer  [.] pace::quic::wire::varint(std::vector<unsigned char, std::allocator<unsigned char> >&, unsigned long)  -  -
0.56%  [kernel.kallsyms]  [k] fib_table_lookup  -  -
0.53%  [kernel.kallsyms]  [k] ____sys_sendmsg  -  -
0.53%  pace_external_peer  [.] pace::quic::native::connection_state::bundle(pace::quic::native::packet_space const&, unsigned long) const  -  -
0.53%  pace_external_peer  [.] pace::http3::(anonymous namespace)::session::flush()  -  -
0.51%  pace_external_peer  [.] aesni_encrypt  -  -
0.51%  [kernel.kallsyms]  [k] __ip_append_data  -  -
0.51%  [kernel.kallsyms]  [k] __rcu_read_lock  -  -
0.51%  pace_external_peer  [.] aesni_ecb_encrypt  -  -
0.48%  pace_external_peer  [.] pace::http3::qpack::encode(unsigned long, pace::http::header_map const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, unsigned long)  -  -
0.48%  pace_external_peer  [.] pace::quic::native::stream::peer_reset() const  -  -
0.48%  pace_external_peer  [.] pace::http::http_dispatch::invoke(pace::http::http_dispatch::invoke(std::shared_ptr<pace::http::http_dispatch>, long, pace::http::request, std::shared_ptr<pace::http::stream_exchange>, unsigned long, unsigned long)::_ZN4pace4http13http_dispatch6invokeESt10shared_ptrIS1_ElNS0_7requestES2_INS0_15stream_exchangeEEmm.Frame*) [clone .actor]  -  -
0.48%  [kernel.kallsyms]  [k] ip_route_output_key_hash_rcu  -  -
0.46%  pace_external_peer  [.] pace::quic::native::connection_state::settle(std::shared_ptr<pace::quic::native::transmission> const&)  -  -
0.46%  pace_external_peer  [.] gcm_cipher_internal  -  -
0.46%  pace_external_peer  [.] pace::http::compression::write_string(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, std::basic_string_view<char, std::char_traits<char> >, unsigned int, unsigned int)  -  -
0.46%  [kernel.kallsyms]  [k] ep_poll_callback  -  -
0.46%  pace_external_peer  [.] pace::http3::(anonymous namespace)::run_server(pace::http3::(anonymous namespace)::run_server(pace::http3::(anonymous namespace)::session&, pace::quic::native::connection&, std::function<pace::task<pace::http::response> (pace::http::request)>, bool)::_ZN4pace5http312_GLOBAL__N_110run_serverERNS1_7sessionERNS_4quic6native10connectionESt8functionIFNS_4taskINS_4http8responseEEENSA_7requestEEEb.Frame*) [clone .actor]  -  -
0.46%  pace_external_peer  [.] EVP_EncryptUpdate  -  -
0.46%  [kernel.kallsyms]  [k] ___sys_sendmsg  -  -
0.45%  [kernel.kallsyms]  [k] sock_wfree  -  -
0.43%  [vdso]  [.] 0x000000000000092e  -  -
0.43%  pace_external_peer  [.] pace::http3::(anonymous namespace)::session::respond(long, pace::http::response, bool)  -  -
0.41%  pace_external_peer  [.] bool pace::http3::(anonymous namespace)::session::receive<pace::quic::native::connection>(pace::quic::native::connection&)  -  -
0.41%  pace_external_peer  [.] pace::io_context::stopped() const  -  -
0.41%  [vdso]  [.] __vdso_clock_gettime  -  -
0.41%  pace_external_peer  [.] pace::http::request::~request()  -  -
0.41%  pace_external_peer  [.] pace::http3::(anonymous namespace)::session::retire_streams()  -  -
0.40%  [kernel.kallsyms]  [k] udp_send_skb  -  -
0.40%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::send_batch(pace::quic::native::engine&, pace::udp::batch_mode)  -  -
0.38%  pace_external_peer  [.] pace::http::request::request(pace::http::request&&)  -  -
0.38%  libc.so.6  [.] 0x000000000016b50d  -  -
0.38%  [kernel.kallsyms]  [k] loopback_xmit  -  -
0.38%  pace_external_peer  [.] CRYPTO_gcm128_encrypt_ctr32  -  -
0.38%  libc.so.6  [.] 0x00000000000a1b54  -  -
0.38%  [kernel.kallsyms]  [k] __alloc_skb  -  -
0.38%  [kernel.kallsyms]  [k] __check_object_size  -  -
0.38%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::send_packets(pace::quic::native::(anonymous namespace)::send_packets(std::shared_ptr<pace::quic::native::engine>)::_ZN4pace4quic6native12_GLOBAL__N_112send_packetsESt10shared_ptrINS1_6engineEE.Frame*) [clone .actor]  -  -
0.38%  [kernel.kallsyms]  [k] _raw_spin_lock_irq  -  -
0.36%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::outgoing_live(pace::quic::native::engine const&, pace::quic::native::outgoing_packet const&, pace::quic::native::socket_binding const&)  -  -
0.35%  pace_external_peer  [.] EVP_CIPHER_CTX_ctrl  -  -
0.35%  [kernel.kallsyms]  [k] __kmalloc_node_track_caller_noprof  -  -
0.35%  pace_external_peer  [.] pace::quic::native::connection_state::stream_for(unsigned long, bool)  -  -
0.33%  [kernel.kallsyms]  [k] copy_msghdr_from_user  -  -
0.33%  libc.so.6  [.] 0x000000000009ec26  -  -
0.33%  pace_external_peer  [.] aesni_gcm_encrypt  -  -
0.33%  pace_external_peer  [.] evp_cipher_init_internal  -  -
0.33%  pace_external_peer  [.] pace::http::http_dispatch::start(long, pace::http::request, std::shared_ptr<pace::http::stream_exchange>, unsigned long)  -  -
0.31%  pace_external_peer  [.] pace::quic::wire::append(std::vector<unsigned char, std::allocator<unsigned char> >&, std::span<unsigned char const, 18446744073709551615ul>)  -  -
0.31%  pace_external_peer  [.] pace::quic::native::connection_state::consumed(pace::quic::native::stream_buffer&, unsigned long)  -  -
0.31%  pace_external_peer  [.] pace::task<pace::http::response> std::__invoke_impl<pace::task<pace::http::response>, pace::task<pace::http::response> (*&)(pace::http::request), pace::http::request>(std::__invoke_other, pace::task<pace::http::response> (*&)(pace::http::request), pace::http::request&&) [clone .isra.0]  -  -
0.31%  [kernel.kallsyms]  [k] __put_user_4  -  -
0.30%  pace_external_peer  [.] pace::crypto::aead::seal(std::span<unsigned char const, 12ul>, std::span<unsigned char const, 18446744073709551615ul>, std::span<unsigned char, 18446744073709551615ul>)  -  -
0.30%  pace_external_peer  [.] pace::http3::wire::engine::submit(long, pace::http::header_map const&, bool)  -  -
0.30%  [kernel.kallsyms]  [k] process_backlog  -  -
0.30%  [kernel.kallsyms]  [k] udp4_lib_lookup2  -  -
0.30%  [kernel.kallsyms]  [k] __udp4_lib_lookup  -  -
0.30%  libc.so.6  [.] 0x00000000000a16b4  -  -
0.30%  [kernel.kallsyms]  [k] fib_compute_spec_dst  -  -
0.28%  pace_external_peer  [.] pace::quic::native::connection::try_accept_stream()  -  -
0.28%  [kernel.kallsyms]  [k] __ip_dev_find  -  -
0.28%  libc.so.6  [.] 0x000000000009ebfb  -  -
0.28%  pace_external_peer  [.] void pace::quic::native::connection_state::ack<false>(pace::quic::wire::kind, pace::quic::wire::frame const&, bool, unsigned int)  -  -
0.28%  [kernel.kallsyms]  [k] ip_send_skb  -  -
0.28%  [kernel.kallsyms]  [k] _raw_spin_unlock_irqrestore  -  -
0.28%  [kernel.kallsyms]  [k] ip_output  -  -
0.28%  [kernel.kallsyms]  [k] entry_SYSCALL_64  -  -
0.28%  [kernel.kallsyms]  [k] ipv4_pktinfo_prepare  -  -
0.28%  [kernel.kallsyms]  [k] __sys_sendmmsg  -  -
0.28%  [kernel.kallsyms]  [k] skb_release_data  -  -
0.25%  pace_external_peer  [.] pace::http::header_map::push_back(pace::http::header_field)  -  -
0.25%  pace_external_peer  [.] CRYPTO_gcm128_finish  -  -
0.25%  libc.so.6  [.] 0x000000000009eda5  -  -
0.25%  pace_external_peer  [.] pace::quic::native::stream::try_read(std::span<std::byte, 18446744073709551615ul>, bool)  -  -
0.25%  [kernel.kallsyms]  [k] apparmor_ip_postroute  -  -
0.25%  pace_external_peer  [.] ossl_param_find_pidx  -  -
0.25%  pace_external_peer  [.] pace::quic::native::connection_state::check(bool) const  -  -
0.25%  pace_external_peer  [.] aesni_ctr32_encrypt_blocks  -  -
0.25%  [kernel.kallsyms]  [k] _raw_spin_lock  -  -
0.25%  [kernel.kallsyms]  [k] kmem_cache_alloc_node_noprof  -  -
0.25%  [kernel.kallsyms]  [k] __netif_receive_skb_core.constprop.0  -  -
0.23%  libc.so.6  [.] 0x000000000009ecb7  -  -
0.23%  libc.so.6  [.] 0x000000000016b595  -  -
0.23%  pace_external_peer  [.] pace::quic::native::engine::send(pace::udp::endpoint, std::vector<unsigned char, std::allocator<unsigned char> >, pace::quic::native::socket_binding const*, bool, bool, std::weak_ptr<pace::quic::native::connection_state>, unsigned int, pace::udp::packet_info const*, bool, std::optional<pace::quic::native::queued_packet> const&, bool*)  -  -
0.23%  pace_external_peer  [.] pace::quic::native::stream::is_unidirectional() const  -  -
0.23%  pace_external_peer  [.] pace::quic::native::outgoing_packet::~outgoing_packet()  -  -
0.23%  [kernel.kallsyms]  [k] _find_next_bit  -  -
0.23%  pace_external_peer  [.] pace::http::response::operator=(pace::http::response&&) [clone .isra.0]  -  -
0.23%  pace_external_peer  [.] _aesni_ctr32_6x  -  -
0.23%  [kernel.kallsyms]  [k] __ip_make_skb  -  -
0.23%  [kernel.kallsyms]  [k] __local_bh_enable_ip  -  -
0.23%  libc.so.6  [.] 0x000000000016b682  -  -
0.21%  libc.so.6  [.] 0x000000000016b6c3  -  -
0.20%  pace_external_peer  [.] std::pair<std::_Rb_tree_iterator<long>, bool> std::_Rb_tree<long, long, std::_Identity<long>, std::less<long>, std::allocator<long> >::_M_insert_unique<long const&>(long const&) [clone .isra.0]  -  -
0.20%  libc.so.6  [.] 0x00000000000a18cc  -  -
0.20%  pace_external_peer  [.] pace::udp::batch_access::try_receive(pace::udp::socket&, std::span<pace::udp::batch_input, 18446744073709551615ul>)  -  -
0.20%  pace_external_peer  [.] ossl_cipher_generic_block_update  -  -
0.20%  pace_external_peer  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&&)  -  -
0.20%  libc.so.6  [.] 0x000000000016b6b4  -  -
0.20%  [kernel.kallsyms]  [k] __dev_queue_xmit  -  -
0.20%  libc.so.6  [.] 0x000000000009eb23  -  -
0.20%  pace_external_peer  [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_release()  -  -
0.20%  [kernel.kallsyms]  [k] ip_make_skb  -  -
0.20%  [kernel.kallsyms]  [k] dev_hard_start_xmit  -  -
0.20%  pace_external_peer  [.] EVP_CipherUpdate  -  -
0.20%  [kernel.kallsyms]  [k] enqueue_to_backlog  -  -
0.20%  [kernel.kallsyms]  [k] kmalloc_size_roundup  -  -
0.20%  [kernel.kallsyms]  [k] kfree  -  -
0.20%  [kernel.kallsyms]  [k] handle_softirqs  -  -
0.20%  pace_external_peer  [.] pace::quic::native::connection_state::validate_ecn(unsigned int, pace::quic::native::packet_space&, pace::quic::wire::frame const&, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >)  -  -
0.18%  pace_external_peer  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::operator=(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&&) [clone .isra.0]  -  -
0.18%  pace_external_peer  [.] CRYPTO_gcm128_setiv  -  -
0.18%  [kernel.kallsyms]  [k] __wake_up_common  -  -
0.18%  libstdc++.so.6.0.33  [.] operator delete(void*)  -  -
0.18%  libc.so.6  [.] 0x00000000000a1240  -  -
0.18%  pace_external_peer  [.] pace::io_context::run_loop()  -  -
0.18%  pace_external_peer  [.] ossl_gcm_set_ctx_params  -  -
0.18%  libc.so.6  [.] 0x00000000000a16a0  -  -
0.18%  [kernel.kallsyms]  [k] ip_rcv_core  -  -
0.18%  libc.so.6  [.] 0x00000000000a18d2  -  -
0.18%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::stream_payload(unsigned long, unsigned long, std::span<unsigned char const, 18446744073709551615ul>, bool)  -  -
0.15%  pace_external_peer  [.] gcm_ghash_avx  -  -
0.15%  pace_external_peer  [.] pace::quic::wire::protection::nonce(unsigned long, unsigned int) const  -  -
0.15%  pace_external_peer  [.] std::_Rb_tree<long, long, std::_Identity<long>, std::less<long>, std::allocator<long> >::erase(long const&) [clone .isra.0]  -  -
0.15%  [kernel.kallsyms]  [k] entry_SYSCALL_64_safe_stack  -  -
0.15%  [kernel.kallsyms]  [k] __check_heap_object  -  -
0.15%  [kernel.kallsyms]  [k] validate_xmit_skb  -  -
0.15%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::write(pace::quic::native::stream_state&, std::span<std::byte const, 18446744073709551615ul>)  -  -
0.15%  [kernel.kallsyms]  [k] native_write_msr  -  -
0.15%  pace_external_peer  [.] EVP_EncryptFinal_ex  -  -
0.15%  pace_external_peer  [.] void pace::quic::native::connection_state::receive<false>(pace::quic::wire::header const&, std::span<unsigned char const, 18446744073709551615ul>, pace::quic::native::path_view)  -  -
0.15%  pace_external_peer  [.] generic_aes_gcm_cipher_update  -  -
0.15%  pace_external_peer  [.] pace::http::compression::decode_huffman(std::basic_string_view<char, std::char_traits<char> >, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >*, unsigned long&, unsigned long)  -  -
0.15%  [kernel.kallsyms]  [k] sock_def_readable  -  -
0.15%  libc.so.6  [.] 0x00000000000a030c  -  -
0.15%  pace_external_peer  [.] pace::http3::wire::engine::close(long, unsigned long)  -  -
0.15%  [kernel.kallsyms]  [k] do_softirq.part.0  -  -
0.15%  pace_external_peer  [.] ossl_param_construct  -  -
0.15%  [kernel.kallsyms]  [k] fib_lookup_good_nhc  -  -
0.13%  pace_external_peer  [.] pace::quic::wire::reader::varint()  -  -
0.13%  [kernel.kallsyms]  [k] ttwu_queue_wakelist  -  -
0.13%  pace_external_peer  [.] ossl_gcm_get_ctx_params  -  -
0.13%  [kernel.kallsyms]  [k] pvclock_clocksource_read_nowd  -  -
0.13%  pace_external_peer  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string<std::allocator<char> >(char const*, std::allocator<char> const&) [clone .constprop.0]  -  -
0.13%  [kernel.kallsyms]  [k] __virt_addr_valid  -  -
0.13%  [kernel.kallsyms]  [k] udp_queue_rcv_one_skb  -  -
0.13%  pace_external_peer  [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda()#1}::operator()() const::{lambda(void*, pace::udp::endpoint const&)#14}::_FUN(void*, pace::udp::endpoint const&)  -  -
0.13%  pace_external_peer  [.] pace::quic::native::loss_history::sent(std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >)  -  -
0.13%  [kernel.kallsyms]  [k] netif_skb_features  -  -
0.13%  libc.so.6  [.] 0x000000000016b540  -  -
0.13%  [kernel.kallsyms]  [k] kmalloc_reserve  -  -
0.13%  [kernel.kallsyms]  [k] do_syscall_64  -  -
0.13%  libc.so.6  [.] 0x000000000009eb1d  -  -
0.13%  pace_external_peer  [.] gcm_init  -  -
0.13%  pace_external_peer  [.] void pace::unique_function<void ()>::invoke_target<pace::quic::native::connection_state::schedule()::{lambda()#1}>(pace::unique_function<void ()>::storage&)  -  -
0.13%  pace_external_peer  [.] pace::quic::native::connection_state::fit_application_frame(pace::quic::native::packet_space&, std::shared_ptr<pace::quic::native::transmission> const&, unsigned long)  -  -
0.13%  libc.so.6  [.] 0x000000000016b576  -  -
0.13%  pace_external_peer  [.] pace::io_context::timer_handle::cancel()  -  -
0.13%  [kernel.kallsyms]  [k] syscall_return_via_sysret  -  -
0.13%  pace_external_peer  [.] pace::http3::(anonymous namespace)::add_headers(pace::http::header_map&, pace::http::header_map const&, pace::http3::limits, bool) [clone .isra.0]  -  -
0.13%  [kernel.kallsyms]  [k] __sk_mem_schedule  -  -
0.13%  [kernel.kallsyms]  [k] udp_rcv  -  -
0.10%  libstdc++.so.6.0.33  [.] std::_Rb_tree_decrement(std::_Rb_tree_node_base const*)  -  -
0.10%  pace_external_peer  [.] pace::quic::wire::protection::seal(std::span<unsigned char, 18446744073709551615ul>, unsigned long, unsigned long, unsigned int)  -  -
0.10%  pace_external_peer  [.] (anonymous namespace)::respond(pace::http::request)  -  -
0.10%  [kernel.kallsyms]  [k] mod_memcg_state  -  -
0.10%  pace_external_peer  [.] pace::quic::native::engine::check() const  -  -
0.10%  pace_external_peer  [.] pace::quic::native::connection_state::idle_deadline() const  -  -
0.10%  libc.so.6  [.] 0x000000000016b6b9  -  -
0.10%  [kernel.kallsyms]  [k] __pv_queued_spin_lock_slowpath  -  -
0.10%  [kernel.kallsyms]  [k] sock_alloc_send_pskb  -  -
0.10%  [kernel.kallsyms]  [k] _find_first_bit  -  -
0.10%  [kernel.kallsyms]  [k] ip_route_output_flow  -  -
0.10%  [kernel.kallsyms]  [k] inet_addr_hash.isra.0  -  -
0.10%  [kernel.kallsyms]  [k] __srcu_read_lock  -  -
0.10%  [kernel.kallsyms]  [k] ip_protocol_deliver_rcu  -  -
0.10%  [kernel.kallsyms]  [k] nf_hook_slow  -  -
0.10%  pace_external_peer  [.] pace::http::compression::read_integer(std::basic_string_view<char, std::char_traits<char> >&, unsigned int, unsigned long&)  -  -
0.10%  [kernel.kallsyms]  [k] ip_rcv_finish_core  -  -
0.10%  [kernel.kallsyms]  [k] __usecs_to_jiffies  -  -
0.10%  pace_external_peer  [.] pace::quic::native::stream::is_local() const  -  -
0.10%  pace_external_peer  [.] pace::http::response::~response()  -  -
0.10%  libstdc++.so.6.0.33  [.] operator new(unsigned long)  -  -
0.10%  [kernel.kallsyms]  [k] raw_local_deliver  -  -
0.10%  pace_external_peer  [.] pace::udp::socket::receive_impl(pace::udp::socket::receive_impl<false>(std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info*)::_ZN4pace3udp6socket12receive_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultINS0_8datagramEEES6_E4typeEEESt4spanISt4byteLm18446744073709551615EEPNS0_11packet_infoE.Frame*) [clone .actor]  -  -
0.10%  [kernel.kallsyms]  [k] x2apic_send_IPI  -  -
0.10%  libc.so.6  [.] 0x00000000000a16b0  -  -
0.10%  libc.so.6  [.] 0x00000000000a18c8  -  -
0.10%  libc.so.6  [.] getenv  -  -
0.10%  pace_external_peer  [.] pace::io_context::spawn(pace::task<void>)  -  -
0.10%  libstdc++.so.6.0.33  [.] malloc@plt  -  -
0.10%  pace_external_peer  [.] CRYPTO_gcm128_decrypt_ctr32  -  -
0.10%  pace_external_peer  [.] memcpy@plt  -  -
0.10%  [kernel.kallsyms]  [k] x64_sys_call  -  -
0.10%  [kernel.kallsyms]  [k] udp4_hwcsum  -  -
0.10%  [kernel.kallsyms]  [k] dst_release  -  -
0.10%  libc.so.6  [.] 0x00000000000a16bf  -  -
0.10%  [kernel.kallsyms]  [k] napi_skb_cache_put  -  -
0.10%  [kernel.kallsyms]  [k] ip_local_deliver_finish  -  -
0.10%  [kernel.kallsyms]  [k] aa_inet_msg_perm  -  -
0.10%  [kernel.kallsyms]  [k] copy_iovec_from_user  -  -
0.10%  pace_external_peer  [.] pace::quic::native::connection_state::stream_frame(pace::quic::wire::frame const&, bool)  -  -
0.10%  libc.so.6  [.] 0x00000000000a100b  -  -
0.10%  libc.so.6  [.] 0x00000000000a01d0  -  -
0.10%  libc.so.6  [.] 0x00000000000a16a4  -  -
0.10%  [kernel.kallsyms]  [k] alloc_skb_with_frags  -  -
0.10%  [kernel.kallsyms]  [k] ip_finish_output  -  -
0.10%  pace_external_peer  [.] void pace::quic::native::engine::receive<false>(pace::quic::native::socket_binding const&, pace::udp::endpoint const&, std::span<unsigned char const, 18446744073709551615ul>, unsigned int, pace::udp::packet_info const*)  -  -
0.10%  [kernel.kallsyms]  [k] eth_type_trans  -  -
0.10%  [kernel.kallsyms]  [k] _copy_from_iter  -  -
0.10%  pace_external_peer  [.] CRYPTO_gcm128_aad  -  -
0.10%  [kernel.kallsyms]  [k] __netif_receive_skb_one_core  -  -
0.10%  pace_external_peer  [.] pace::http::router const* std::function<pace::task<pace::http::response> (pace::http::request)>::target<pace::http::router>() const  -  -
0.09%  pace_external_peer  [.] CRYPTO_gcm128_tag  -  -
0.08%  pace_external_peer  [.] pace::http::response::response(pace::http::response&&)  -  -
0.08%  pace_external_peer  [.] pace::http3::(anonymous namespace)::session::provide(void*, long)  -  -
0.08%  pace_external_peer  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_dispose()  -  -
0.08%  [kernel.kallsyms]  [k] security_sk_classify_flow  -  -
0.08%  pace_external_peer  [.] pace::crypto::header_protection::mask(std::span<unsigned char const, 16ul>)  -  -
0.08%  pace_external_peer  [.] bool std::operator==<char, std::char_traits<char>, std::allocator<char> >(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&, char const*)  -  -
0.08%  [kernel.kallsyms]  [k] move_addr_to_user  -  -
0.08%  libc.so.6  [.] 0x0000000000127462  -  -
0.08%  libstdc++.so.6.0.33  [.] operator delete(void*, unsigned long)  -  -
0.08%  [kernel.kallsyms]  [k] udp_unicast_rcv_skb  -  -
0.08%  pace_external_peer  [.] void pace::quic::native::connection_state::frames<false>(pace::quic::wire::kind, pace::quic::wire::plaintext const&, unsigned long, pace::quic::native::path_view)  -  -
0.08%  pace_external_peer  [.] cipher_hw_aesni_ecb  -  -
0.08%  [kernel.kallsyms]  [k] __ip_finish_output  -  -
0.08%  libc.so.6  [.] 0x00000000000a14ca  -  -
0.08%  pace_external_peer  [.] aesni_set_encrypt_key  -  -
0.08%  pace_external_peer  [.] std::_Rb_tree_iterator<std::pair<long const, pace::http3::wire::(anonymous namespace)::output_stream> > std::_Rb_tree<long, std::pair<long const, pace::http3::wire::(anonymous namespace)::output_stream>, std::_Select1st<std::pair<long const, pace::http3::wire::(anonymous namespace)::output_stream> >, std::less<long>, std::allocator<std::pair<long const, pace::http3::wire::(anonymous namespace)::output_stream> > >::_M_emplace_hint_unique<std::piecewise_construct_t const&, std::tuple<long const&>, std::tuple<> >(std::_Rb_tree_const_iterator<std::pair<long const, pace::http3::wire::(anonymous namespace)::output_stream> >, std::piecewise_construct_t const&, std::tuple<long const&>&&, std::tuple<>&&) [clone .constprop.0] [clone .isra.0]  -  -
0.08%  [kernel.kallsyms]  [k] move_addr_to_kernel  -  -
0.08%  [kernel.kallsyms]  [k] ip_setup_cork.constprop.0  -  -
0.08%  pace_external_peer  [.] EVP_CIPHER_get_block_size  -  -
0.08%  [kernel.kallsyms]  [k] udp_recvmsg  -  -
0.08%  pace_external_peer  [.] std::_Rb_tree_iterator<std::pair<long const, pace::http3::wire::(anonymous namespace)::input_stream> > std::_Rb_tree<long, std::pair<long const, pace::http3::wire::(anonymous namespace)::input_stream>, std::_Select1st<std::pair<long const, pace::http3::wire::(anonymous namespace)::input_stream> >, std::less<long>, std::allocator<std::pair<long const, pace::http3::wire::(anonymous namespace)::input_stream> > >::_M_emplace_hint_unique<std::piecewise_construct_t const&, std::tuple<long const&>, std::tuple<> >(std::_Rb_tree_const_iterator<std::pair<long const, pace::http3::wire::(anonymous namespace)::input_stream> >, std::piecewise_construct_t const&, std::tuple<long const&>&&, std::tuple<>&&) [clone .constprop.0] [clone .isra.0]  -  -
0.08%  libc.so.6  [.] 0x000000000009ee3b  -  -
0.08%  libc.so.6  [.] 0x000000000016aae4  -  -
0.08%  [kernel.kallsyms]  [k] _raw_spin_unlock_irq  -  -
0.08%  [kernel.kallsyms]  [k] ip_cmsg_recv_offset  -  -
0.08%  libc.so.6  [.] 0x00000000000a1456  -  -
0.08%  libc.so.6  [.] 0x00000000000a1b50  -  -
0.08%  pace_external_peer  [.] pace::quic::native::connection_state::refresh()  -  -
0.08%  pace_external_peer  [.] std::deque<std::shared_ptr<pace::quic::native::transmission>, std::allocator<std::shared_ptr<pace::quic::native::transmission> > >::_M_erase(std::_Deque_iterator<std::shared_ptr<pace::quic::native::transmission>, std::shared_ptr<pace::quic::native::transmission>&, std::shared_ptr<pace::quic::native::transmission>*>)  -  -
0.08%  libc.so.6  [.] 0x000000000009ec83  -  -
0.08%  libc.so.6  [.] 0x000000000016aac0  -  -
0.08%  libc.so.6  [.] 0x0000000000062d06  -  -
0.08%  [kernel.kallsyms]  [k] xfrm_lookup_with_ifid  -  -
0.08%  libc.so.6  [.] 0x000000000016b5a0  -  -
0.08%  [kernel.kallsyms]  [k] tomoyo_domain  -  -
0.08%  libc.so.6  [.] 0x00000000000a1bdb  -  -
0.08%  libc.so.6  [.] 0x000000000016e35d  -  -
0.08%  libc.so.6  [.] 0x000000000016b500  -  -
0.08%  [kernel.kallsyms]  [k] try_to_wake_up  -  -
0.08%  [kernel.kallsyms]  [k] ipv4_mtu  -  -
0.08%  [kernel.kallsyms]  [k] choose_idle_cpu  -  -
0.08%  [kernel.kallsyms]  [k] __sk_mem_raise_allocated  -  -
0.08%  pace_external_peer  [.] pace::io_context::completed(void*, std::__n4861::coroutine_handle<void>)  -  -
0.08%  [kernel.kallsyms]  [k] tomoyo_init_request_info  -  -
0.08%  pace_external_peer  [.] pace::http3::wire::engine::state::read(long, std::basic_string_view<char, std::char_traits<char> >, bool)  -  -
0.08%  libc.so.6  [.] 0x000000000016b6be  -  -
0.08%  libc.so.6  [.] 0x000000000009eb5d  -  -
0.08%  [kernel.kallsyms]  [k] hook_socket_sendmsg  -  -
0.08%  pace_external_peer  [.] std::_Rb_tree<long, long, std::_Identity<long>, std::less<long>, std::allocator<long> >::_M_erase(std::_Rb_tree_node<long>*) [clone .isra.0]  -  -
0.08%  libc.so.6  [.] 0x000000000016e365  -  -
0.08%  libc.so.6  [.] 0x00000000001273fb  -  -
0.08%  pace_external_peer  [.] __gnu_cxx::__enable_if<std::__is_random_access_iter<std::shared_ptr<pace::quic::native::transmission>*, std::iterator_traits<std::shared_ptr<pace::quic::native::transmission>*>::iterator_category>::__value, std::_Deque_iterator<std::shared_ptr<pace::quic::native::transmission>, std::shared_ptr<pace::quic::native::transmission>&, std::shared_ptr<pace::quic::native::transmission>*> >::__type std::__copy_move_backward_a1<true, std::shared_ptr<pace::quic::native::transmission>*, std::shared_ptr<pace::quic::native::transmission> >(std::shared_ptr<pace::quic::native::transmission>*, std::shared_ptr<pace::quic::native::transmission>*, std::_Deque_iterator<std::shared_ptr<pace::quic::native::transmission>, std::shared_ptr<pace::quic::native::transmission>&, std::shared_ptr<pace::quic::native::transmission>*>)  -  -
0.08%  [kernel.kallsyms]  [k] __import_iovec  -  -
0.08%  pace_external_peer  [.] pace::quic::native::stream::try_write(std::span<std::byte const, 18446744073709551615ul>)  -  -
0.08%  [kernel.kallsyms]  [k] ____sys_recvmsg  -  -
0.08%  pace_external_peer  [.] EVP_DecryptUpdate  -  -
0.08%  libc.so.6  [.] 0x000000000016b57c  -  -
0.08%  pace_external_peer  [.] pace::promise_base::operator new(unsigned long)  -  -
0.08%  libc.so.6  [.] 0x00000000000a132a  -  -
0.08%  [kernel.kallsyms]  [k] __wake_up_sync_key  -  -
0.08%  pace_external_peer  [.] operator delete(void*, unsigned long)@plt  -  -
0.08%  pace_external_peer  [.] evp_do_ciph_ctx_getparams  -  -
0.08%  libc.so.6  [.] 0x00000000000a134a  -  -
0.05%  pace_external_peer  [.] ossl_prov_drbg_generate  -  -
0.05%  libc.so.6  [.] 0x00000000000a18ec  -  -
0.05%  libc.so.6  [.] 0x00000000000a02e0  -  -
0.05%  pace_external_peer  [.] std::__shared_ptr<pace::quic::native::connection_state, (__gnu_cxx::_Lock_policy)2>::__shared_ptr(std::__weak_ptr<pace::quic::native::connection_state, (__gnu_cxx::_Lock_policy)2> const&, std::nothrow_t) [clone .constprop.0]  -  -
0.05%  libc.so.6  [.] 0x000000000009ee08  -  -
0.05%  libc.so.6  [.] clock_gettime  -  -
0.05%  [kernel.kallsyms]  [k] __x64_sys_recvmmsg  -  -
0.05%  [kernel.kallsyms]  [k] try_charge_memcg  -  -
0.05%  pace_external_peer  [.] pace::http::header_map::header_map(std::initializer_list<pace::http::header_field>)  -  -
0.05%  libstdc++.so.6.0.33  [.] operator delete(void*)@plt  -  -
0.05%  libc.so.6  [.] 0x00000000000a1848  -  -
0.05%  [kernel.kallsyms]  [k] current_check_access_socket  -  -
0.05%  pace_external_peer  [.] pace::promise_base::~promise_base()  -  -
0.05%  pace_external_peer  [.] pace::http3::(anonymous namespace)::session::end_stream(void*, long)  -  -
0.05%  libc.so.6  [.] 0x000000000016c060  -  -
0.05%  libc.so.6  [.] 0x000000000016b590  -  -
0.05%  pace_external_peer  [.] std::_Sp_counted_ptr_inplace<pace::quic::native::stream_buffer, std::allocator<void>, (__gnu_cxx::_Lock_policy)2>::_M_dispose()  -  -
0.05%  pace_external_peer  [.] cipher_generic_init_internal  -  -
0.05%  libc.so.6  [.] 0x000000000006292e  -  -
0.05%  [kernel.kallsyms]  [k] skb_clone_tx_timestamp  -  -
0.05%  [kernel.kallsyms]  [k] __kmalloc_noprof  -  -
0.05%  pace_external_peer  [.] inc_128  -  -
0.05%  pace_external_peer  [.] pace::quic::native::loss_history::resolve(unsigned long, pace::quic::native::loss_history::outcome, std::chrono::duration<long, std::ratio<1l, 1000000l> >)  -  -
0.05%  [kernel.kallsyms]  [k] udp_rmem_release  -  -
0.05%  libstdc++.so.6.0.33  [.] std::_V2::system_category()  -  -
0.05%  pace_external_peer  [.] gcm_gmult_clmul  -  -
0.05%  [kernel.kallsyms]  [k] ip_send_check  -  -
0.05%  pace_external_peer  [.] EVP_CipherInit_ex  -  -
0.05%  pace_external_peer  [.] pace::quic::wire::read_frame(pace::quic::wire::reader&, pace::quic::wire::kind)  -  -
0.05%  pace_external_peer  [.] pace::http::multiplex_fields::valid_regular_field(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}::operator()(unsigned char) const [clone .isra.0]  -  -
0.05%  pace_external_peer  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace(unsigned long, unsigned long, char const*, unsigned long)  -  -
0.05%  [kernel.kallsyms]  [k] security_sock_rcv_skb  -  -
0.05%  [kernel.kallsyms]  [k] __ip_local_out  -  -
0.05%  [kernel.kallsyms]  [k] tomoyo_check_inet_address  -  -
0.05%  [kernel.kallsyms]  [k] __smp_call_single_queue  -  -
0.05%  [kernel.kallsyms]  [k] fpregs_assert_state_consistent  -  -
0.05%  libc.so.6  [.] 0x000000000016b51d  -  -
0.05%  libc.so.6  [.] 0x000000000016e340  -  -
0.05%  pace_external_peer  [.] pace::quic::native::connection_state::resolve(pace::quic::native::sent_packet const&, pace::quic::native::loss_history::outcome, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, unsigned int) [clone .constprop.0]  -  -
0.05%  pace_external_peer  [.] pace::quic::wire::integer(std::vector<unsigned char, std::allocator<unsigned char> >&, unsigned int, unsigned long)  -  -
0.05%  pace_external_peer  [.] pace::quic::native::connection::wait_events(pace::quic::native::connection::wait_events()::_ZN4pace4quic6native10connection11wait_eventsEv.Frame*) [clone .actor]  -  -
0.05%  libc.so.6  [.] 0x00000000000a1677  -  -
0.05%  libc.so.6  [.] 0x00000000000a020f  -  -
0.05%  libc.so.6  [.] 0x000000000016b07d  -  -
0.05%  [kernel.kallsyms]  [k] sk_filter_trim_cap  -  -
0.05%  libc.so.6  [.] 0x000000000009ec00  -  -
0.05%  pace_external_peer  [.] ossl_cipher_hw_generic_ctr  -  -
0.05%  [kernel.kallsyms]  [k] skb_pull_rcsum  -  -
0.05%  pace_external_peer  [.] pace::http::join_cookie_fields(pace::http::header_map&)  -  -
0.05%  [kernel.kallsyms]  [k] kmem_cache_alloc_noprof  -  -
0.05%  libc.so.6  [.] 0x000000000016ab21  -  -
0.05%  libc.so.6  [.] 0x00000000000a1670  -  -
0.05%  pace_external_peer  [.] pace::http3::wire::engine::state::read_frames(long, pace::http3::wire::(anonymous namespace)::input_stream&, std::basic_string_view<char, std::char_traits<char> >, bool)  -  -
0.05%  pace_external_peer  [.] std::_Rb_tree_iterator<std::pair<unsigned long const, std::shared_ptr<pace::quic::native::stream_buffer> > > std::_Rb_tree<unsigned long, std::pair<unsigned long const, std::shared_ptr<pace::quic::native::stream_buffer> >, std::_Select1st<std::pair<unsigned long const, std::shared_ptr<pace::quic::native::stream_buffer> > >, std::less<unsigned long>, std::allocator<std::pair<unsigned long const, std::shared_ptr<pace::quic::native::stream_buffer> > > >::_M_emplace_hint_unique<unsigned long&, std::shared_ptr<pace::quic::native::stream_buffer>&>(std::_Rb_tree_const_iterator<std::pair<unsigned long const, std::shared_ptr<pace::quic::native::stream_buffer> > >, unsigned long&, std::shared_ptr<pace::quic::native::stream_buffer>&)  -  -
0.05%  pace_external_peer  [.] pace::quic::native::connection_state::has_validated_extra() const  -  -
0.05%  libc.so.6  [.] 0x00000000000a02e7  -  -
0.05%  libc.so.6  [.] inet_pton  -  -
0.05%  pace_external_peer  [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#1}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::operator()(pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#1}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::operator()(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&) const::_ZZZN4pace4quic13engine_access7factoryINS0_16default_policiesEZNS1_7factoryIS3_EENS0_6native14policy_factoryEvEUlvE_ZNS1_7factoryIS3_S7_EES6_T0_NSt11conditionalIX9is_same_vINT_9packet_ioENS0_2io8injectedEEESt8optionalISE_EDnE4typeEEUlvE_EES6_S9_SI_T1_ENUlRNS_10io_contextENS_3udp8endpointEjE_clESM_SO_jENKUlPvSt4spanISt4byteLm18446744073709551615EERNSN_11packet_infoEE_clESQ_ST_SV_.Frame*) [clone .actor]  -  -
0.05%  pace_external_peer  [.] std::_Rb_tree<std::vector<unsigned char, std::allocator<unsigned char> >, std::pair<std::vector<unsigned char, std::allocator<unsigned char> > const, std::weak_ptr<pace::quic::native::connection_state> >, std::_Select1st<std::pair<std::vector<unsigned char, std::allocator<unsigned char> > const, std::weak_ptr<pace::quic::native::connection_state> > >, std::less<std::vector<unsigned char, std::allocator<unsigned char> > >, std::allocator<std::pair<std::vector<unsigned char, std::allocator<unsigned char> > const, std::weak_ptr<pace::quic::native::connection_state> > > >::find(std::vector<unsigned char, std::allocator<unsigned char> > const&)  -  -
0.05%  [kernel.kallsyms]  [k] do_recvmmsg  -  -
0.05%  [kernel.kallsyms]  [k] __x86_indirect_thunk_rax  -  -
0.05%  [kernel.kallsyms]  [k] __xfrm_policy_check2.constprop.0  -  -
0.05%  pace_external_peer  [.] pace::http::multiplex_fields::valid_authority(std::basic_string_view<char, std::char_traits<char> >)  -  -
0.05%  libc.so.6  [.] 0x00000000000a1b75  -  -
0.05%  libc.so.6  [.] 0x00000000000a12f9  -  -
0.05%  [kernel.kallsyms]  [k] find_exception  -  -
0.05%  libc.so.6  [.] __sendmmsg  -  -
0.05%  pace_external_peer  [.] pace::udp::(anonymous namespace)::decode_control(msghdr&)  -  -
0.05%  libc.so.6  [.] 0x00000000000a1852  -  -
0.05%  [kernel.kallsyms]  [k] security_socket_sendmsg  -  -
0.05%  [kernel.kallsyms]  [k] ip_generic_getfrag  -  -
0.05%  [kernel.kallsyms]  [k] put_cmsg  -  -
0.05%  pace_external_peer  [.] pace::quic::native::connection::try_receive_datagram()  -  -
0.05%  [kernel.kallsyms]  [k] inet_recvmsg  -  -
0.05%  pace_external_peer  [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::__shared_count(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&)  -  -
0.05%  pace_external_peer  [.] std::_Rb_tree_iterator<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> > std::_Rb_tree<long, std::pair<long const, pace::http3::(anonymous namespace)::stream_state>, std::_Select1st<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> >, std::less<long>, std::allocator<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> > >::_M_emplace_hint_unique<std::piecewise_construct_t const&, std::tuple<long const&>, std::tuple<> >(std::_Rb_tree_const_iterator<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> >, std::piecewise_construct_t const&, std::tuple<long const&>&&, std::tuple<>&&) [clone .constprop.0] [clone .isra.0]  -  -
0.05%  pace_external_peer  [.] CRYPTO_gcm128_encrypt  -  -
0.05%  [kernel.kallsyms]  [k] barn_replace_empty_sheaf  -  -
0.05%  pace_external_peer  [.] ossl_gcm_stream_update  -  -
0.05%  pace_external_peer  [.] pace::task<pace::http::response>::awaiter::await_resume()  -  -
0.05%  libc.so.6  [.] 0x00000000000a1895  -  -
0.05%  pace_external_peer  [.] std::_Sp_counted_ptr_inplace<pace::quic::native::stream_state, std::allocator<void>, (__gnu_cxx::_Lock_policy)2>::_M_dispose()  -  -
0.05%  libstdc++.so.6.0.33  [.] std::chrono::_V2::steady_clock::now()  -  -
0.05%  [kernel.kallsyms]  [k] __x64_sys_epoll_wait  -  -
0.05%  [vdso]  [.] 0x000000000000096d  -  -
0.05%  pace_external_peer  [.] pace::udp::socket::receive_from(std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)  -  -
0.05%  libc.so.6  [.] 0x00000000000a1337  -  -
0.05%  libc.so.6  [.] 0x000000000016b081  -  -
0.05%  [kernel.kallsyms]  [k] skb_network_protocol  -  -
0.05%  pace_external_peer  [.] pace::quic::cc::window_controller::pacing_rate() const  -  -
0.05%  [kernel.kallsyms]  [k] default_wake_function  -  -
0.05%  pace_external_peer  [.] void pace::unique_function<void ()>::invoke_target<pace::quic::native::connection_state::refresh()::{lambda()#1}>(pace::unique_function<void ()>::storage&)  -  -
0.05%  pace_external_peer  [.] std::_Function_handler<void (), pace::http3::(anonymous namespace)::run_server(pace::http3::(anonymous namespace)::session&, pace::quic::native::connection&, std::function<pace::task<pace::http::response> (pace::http::request)>, bool)::{lambda()#1}>::_M_invoke(std::_Any_data const&)  -  -
0.05%  libc.so.6  [.] 0x000000000008f3cd  -  -
0.05%  libstdc++.so.6.0.33  [.] std::_Rb_tree_increment(std::_Rb_tree_node_base const*)  -  -
0.05%  [kernel.kallsyms]  [k] check_stack_object  -  -
0.05%  pace_external_peer  [.] pace::quic::native::engine::output_available()  -  -
0.05%  libc.so.6  [.] 0x000000000009ed88  -  -
0.05%  [kernel.kallsyms]  [k] backlog_lock_irq_save  -  -
0.05%  pace_external_peer  [.] pace::http3::(anonymous namespace)::read_string(std::basic_string_view<char, std::char_traits<char> >&, unsigned int, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, unsigned long, pace::http3::qpack::error_code)  -  -
0.05%  pace_external_peer  [.] pace::cancellation_token::error() const  -  -
0.05%  pace_external_peer  [.] pace::quic::native::outgoing_packet::outgoing_packet(pace::quic::native::outgoing_packet&&)  -  -
0.05%  pace_external_peer  [.] std::__cxx11::to_string(unsigned long)  -  -
0.05%  pace_external_peer  [.] pace::quic::cc::cubic::on_ack(pace::quic::cc::sample const&)  -  -
0.05%  pace_external_peer  [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda(pace::io_context&, pace::udp::endpoint, unsigned int)#2}::operator()(pace::io_context&, pace::udp::endpoint, unsigned int)::{lambda(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)#1}::_FUN(void*, std::span<std::byte, 18446744073709551615ul>, pace::udp::packet_info&)  -  -
0.05%  pace_external_peer  [.] pace::quic::native::assembler::insert(unsigned long, std::span<unsigned char const, 18446744073709551615ul>)  -  -
0.05%  [vdso]  [.] 0x0000000000000952  -  -
0.05%  [kernel.kallsyms]  [k] ip_cmsg_send  -  -
0.05%  libc.so.6  [.] 0x000000000016b580  -  -
0.05%  libc.so.6  [.] 0x00000000000a1271  -  -
0.05%  [kernel.kallsyms]  [k] fdget  -  -
0.05%  pace_external_peer  [.] ossl_gcm_stream_final  -  -
0.05%  pace_external_peer  [.] ossl_gcm_cipher_final  -  -
0.05%  libc.so.6  [.] 0x000000000016aac5  -  -
0.05%  [vdso]  [.] 0x0000000000000916  -  -
0.05%  pace_external_peer  [.] void pace::quic::native::connection_state::timeout<false>()  -  -
0.05%  libc.so.6  [.] recvmsg  -  -
0.03%  libc.so.6  [.] 0x0000000000064560  -  -
0.03%  libc.so.6  [.] 0x00000000000a035d  -  -
0.03%  libc.so.6  [.] 0x000000000016e369  -  -
0.03%  libc.so.6  [.] 0x00000000000a1341  -  -
0.03%  pace_external_peer  [.] get_string_internal  -  -
0.03%  [kernel.kallsyms]  [k] select_task_rq_fair  -  -
0.03%  pace_external_peer  [.] void pace::unique_function<void ()>::destroy_target<pace::quic::native::connection_state::schedule()::{lambda()#1}>(pace::unique_function<void ()>::storage&)  -  -
0.03%  libc.so.6  [.] 0x0000000000127448  -  -
0.03%  libc.so.6  [.] 0x000000000016aace  -  -
0.03%  pace_external_peer  [.] EVP_CIPHER_CTX_get_iv_length  -  -
0.03%  pace_external_peer  [.] set_string_internal  -  -
0.03%  libstdc++.so.6.0.33  [.] std::_Rb_tree_decrement(std::_Rb_tree_node_base*)  -  -
0.03%  pace_external_peer  [.] EVP_CipherFinal_ex  -  -
0.03%  [kernel.kallsyms]  [k] bpf_lsm_socket_sock_rcv_skb  -  -
0.03%  libstdc++.so.6.0.33  [.] std::__detail::_List_node_base::_M_unhook()  -  -
0.03%  libc.so.6  [.] 0x00000000000a11f6  -  -
0.03%  libc.so.6  [.] 0x00000000000a1841  -  -
0.03%  pace_external_peer  [.] cipher_hw_aesni_initkey  -  -
0.03%  pace_external_peer  [.] pace::quic::native::packet_space::ack_frame(std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, std::optional<unsigned int>) const  -  -
0.03%  libc.so.6  [.] 0x00000000000a180a  -  -
0.03%  libc.so.6  [.] 0x00000000000a1953  -  -
0.03%  libc.so.6  [.] 0x00000000000a1b70  -  -
0.03%  libc.so.6  [.] 0x00000000000a1001  -  -
0.03%  pace_external_peer  [.] operator new(unsigned long)@plt  -  -
0.03%  libc.so.6  [.] 0x000000000016b105  -  -
0.03%  pace_external_peer  [.] pace::cancellation_registration::~cancellation_registration()  -  -
0.03%  libc.so.6  [.] 0x00000000000a0ffd  -  -
0.03%  [kernel.kallsyms]  [k] entity_lag.isra.0  -  -
0.03%  libc.so.6  [.] 0x000000000008f3a7  -  -
0.03%  libc.so.6  [.] 0x00000000000a01bf  -  -
0.03%  libc.so.6  [.] 0x000000000009edc0  -  -
0.03%  libc.so.6  [.] 0x000000000016b554  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::peer_stop() const  -  -
0.03%  libc.so.6  [.] 0x00000000000a129e  -  -
0.03%  libc.so.6  [.] 0x000000000009eb17  -  -
0.03%  libstdc++.so.6.0.33  [.] std::_V2::generic_category()  -  -
0.03%  libc.so.6  [.] 0x00000000000a0331  -  -
0.03%  [kernel.kallsyms]  [k] __raise_softirq_irqoff  -  -
0.03%  libc.so.6  [.] 0x00000000000a0392  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::sent_marked(unsigned int)  -  -
0.03%  libc.so.6  [.] 0x00000000000a121a  -  -
0.03%  pace_external_peer  [.] void pace::quic::native::connection_state::detect_loss<false>(pace::quic::native::packet_space&, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, unsigned int)  -  -
0.03%  libc.so.6  [.] 0x00000000000a0ff5  -  -
0.03%  libc.so.6  [.] 0x00000000000a183f  -  -
0.03%  libc.so.6  [.] 0x000000000016b688  -  -
0.03%  pace_external_peer  [.] pace::quic::native::packet_space::remember(unsigned long, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, unsigned int)  -  -
0.03%  pace_external_peer  [.] OSSL_PARAM_construct_octet_string  -  -
0.03%  libc.so.6  [.] 0x00000000000627c3  -  -
0.03%  libc.so.6  [.] 0x000000000016d9d3  -  -
0.03%  libc.so.6  [.] 0x000000000016bf80  -  -
0.03%  libc.so.6  [.] 0x000000000016b6cb  -  -
0.03%  libc.so.6  [.] 0x00000000000a1960  -  -
0.03%  libc.so.6  [.] 0x00000000000a1d30  -  -
0.03%  pace_external_peer  [.] decltype(auto) std::__do_visit<void, std::__detail::__variant::_Variant_storage<false, std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >::_M_reset()::{lambda(auto:1&&)#1}, std::variant<std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >&>(std::__detail::__variant::_Variant_storage<false, std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >::_M_reset()::{lambda(auto:1&&)#1}&&, std::variant<std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >&) [clone .isra.0]  -  -
0.03%  [kernel.kallsyms]  [k] __list_add_valid_or_report  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::~stream()  -  -
0.03%  pace_external_peer  [.] void pace::unique_function<void ()>::move_target<pace::io_context::on_cancel(pace::cancellation_token, pace::unique_function<void (std::error_code)>)::{lambda()#1}>(pace::unique_function<void ()>::storage&, pace::unique_function<void ()>::storage&)  -  -
0.03%  libc.so.6  [.] 0x000000000016b6da  -  -
0.03%  pace_external_peer  [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_weak_release()  -  -
0.03%  libc.so.6  [.] 0x00000000000a192c  -  -
0.03%  pace_external_peer  [.] pace::udp::(anonymous namespace)::encode_control(pace::udp::(anonymous namespace)::control_buffer&, pace::udp::packet_info const&, pace::address_family)  -  -
0.03%  [kernel.kallsyms]  [k] __put_user_nocheck_8  -  -
0.03%  [kernel.kallsyms]  [k] ip_rcv  -  -
0.03%  [kernel.kallsyms]  [k] udp_queue_rcv_skb  -  -
0.03%  libc.so.6  [.] 0x00000000000a181b  -  -
0.03%  pace_external_peer  [.] pace::io_context::cancellation_handle::~cancellation_handle()  -  -
0.03%  libc.so.6  [.] pthread_cond_destroy  -  -
0.03%  [kernel.kallsyms]  [k] hrtimer_bases_first  -  -
0.03%  libc.so.6  [.] 0x000000000016c047  -  -
0.03%  [kernel.kallsyms]  [k] qdisc_pkt_len_segs_init  -  -
0.03%  libc.so.6  [.] 0x000000000009ed38  -  -
0.03%  libc.so.6  [.] 0x000000000016c090  -  -
0.03%  [kernel.kallsyms]  [k] __x64_sys_sendmsg  -  -
0.03%  [kernel.kallsyms]  [k] tmigr_requires_handle_remote  -  -
0.03%  pace_external_peer  [.] std::_Rb_tree_increment(std::_Rb_tree_node_base const*)@plt  -  -
0.03%  libc.so.6  [.] 0x000000000016b556  -  -
0.03%  libc.so.6  [.] 0x00000000000a10d8  -  -
0.03%  libc.so.6  [.] 0x000000000009ee03  -  -
0.03%  libc.so.6  [.] 0x00000000000a0246  -  -
0.03%  [kernel.kallsyms]  [k] ip_local_deliver  -  -
0.03%  libc.so.6  [.] 0x000000000016c094  -  -
0.03%  libc.so.6  [.] 0x0000000000063c58  -  -
0.03%  [kernel.kallsyms]  [k] raise_softirq_irqoff  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::credit(unsigned long)  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::flush<false>()::{lambda()#1}::operator()() const  -  -
0.03%  libc.so.6  [.] 0x000000000005a270  -  -
0.03%  [kernel.kallsyms]  [k] skb_attempt_defer_free  -  -
0.03%  libc.so.6  [.] 0x000000000008f3c4  -  -
0.03%  libc.so.6  [.] 0x00000000000a125a  -  -
0.03%  pace_external_peer  [.] inet_pton@plt  -  -
0.03%  libc.so.6  [.] 0x00000000000a01d8  -  -
0.03%  libc.so.6  [.] 0x000000000009eaf8  -  -
0.03%  libc.so.6  [.] 0x0000000000063589  -  -
0.03%  [kernel.kallsyms]  [k] xfrm_lookup_route  -  -
0.03%  [kernel.kallsyms]  [k] ep_remove_file.isra.0  -  -
0.03%  pace_external_peer  [.] memset@plt  -  -
0.03%  libc.so.6  [.] 0x00000000000a1d36  -  -
0.03%  libstdc++.so.6.0.33  [.] free@plt  -  -
0.03%  [kernel.kallsyms]  [k] kvm_guest_apic_eoi_write  -  -
0.03%  libc.so.6  [.] 0x00000000000a1689  -  -
0.03%  [kernel.kallsyms]  [k] __pcs_replace_empty_main  -  -
0.03%  pace_external_peer  [.] OSSL_PARAM_set_uint32  -  -
0.03%  libc.so.6  [.] 0x000000000016c036  -  -
0.03%  libc.so.6  [.] 0x000000000016b088  -  -
0.03%  [kernel.kallsyms]  [k] inet_lookup_reuseport  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::release(pace::quic::native::stream_buffer&)  -  -
0.03%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::receive_packets(pace::quic::native::(anonymous namespace)::receive_packets<false>(std::weak_ptr<pace::quic::native::engine>, pace::quic::native::socket_binding)::_ZN4pace4quic6native12_GLOBAL__N_115receive_packetsILb0EEENS_4taskIvEESt8weak_ptrINS1_6engineEENS1_14socket_bindingE.Frame*) [clone .actor]  -  -
0.03%  [kernel.kallsyms]  [k] skb_page_frag_refill  -  -
0.03%  [kernel.kallsyms]  [k] __put_user_nocheck_4  -  -
0.03%  libc.so.6  [.] pthread_getspecific  -  -
0.03%  libc.so.6  [.] 0x00000000000a1216  -  -
0.03%  libc.so.6  [.] 0x0000000000127401  -  -
0.03%  libc.so.6  [.] 0x00000000000a1767  -  -
0.03%  pace_external_peer  [.] decltype(auto) std::__do_visit<std::__detail::__variant::__variant_idx_cookie, std::__detail::__variant::_Move_assign_base<false, std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >::operator=(std::__detail::__variant::_Move_assign_base<false, std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >&&)::{lambda(auto:1&&, auto:2)#1}, std::variant<std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >&>(std::__detail::__variant::_Move_assign_base<false, std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >::operator=(std::__detail::__variant::_Move_assign_base<false, std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >&&)::{lambda(auto:1&&, auto:2)#1}&&, std::variant<std::monostate, pace::http::header_field, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >&)  -  -
0.03%  libc.so.6  [.] 0x000000000016b060  -  -
0.03%  pace_external_peer  [.] ossl_gcm_dinit  -  -
0.03%  libc.so.6  [.] 0x000000000016b08e  -  -
0.03%  [kernel.kallsyms]  [k] __task_pid_nr_ns  -  -
0.03%  libc.so.6  [.] 0x00000000000a16ac  -  -
0.03%  libc.so.6  [.] 0x00000000000a1460  -  -
0.03%  libc.so.6  [.] 0x00000000000a0304  -  -
0.03%  [kernel.kallsyms]  [k] sock_recvmsg  -  -
0.03%  libc.so.6  [.] 0x000000000016b6d0  -  -
0.03%  [kernel.kallsyms]  [k] error_entry  -  -
0.03%  pace_external_peer  [.] drbg_ctr_get_ctx_params  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::ack_mtu(unsigned int, pace::quic::wire::frame const&, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >)  -  -
0.03%  libc.so.6  [.] epoll_wait  -  -
0.03%  libc.so.6  [.] 0x000000000009eaf4  -  -
0.03%  pace_external_peer  [.] void std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_construct<char*>(char*, char*, std::forward_iterator_tag) [clone .isra.0]  -  -
0.03%  pace_external_peer  [.] void std::deque<std::shared_ptr<pace::quic::native::stream_buffer>, std::allocator<std::shared_ptr<pace::quic::native::stream_buffer> > >::_M_push_back_aux<std::shared_ptr<pace::quic::native::stream_buffer> const&>(std::shared_ptr<pace::quic::native::stream_buffer> const&)  -  -
0.03%  pace_external_peer  [.] pace::http3::wire::engine::state::decode_fields(long, pace::http3::wire::(anonymous namespace)::input_stream&, std::basic_string_view<char, std::char_traits<char> >, pace::http3::qpack::prefix)  -  -
0.03%  libc.so.6  [.] 0x00000000000a1d62  -  -
0.03%  libc.so.6  [.] 0x00000000000a02f0  -  -
0.03%  pace_external_peer  [.] pace::task<pace::udp::datagram>::awaiter::await_resume()  -  -
0.03%  libc.so.6  [.] 0x000000000016b73a  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::check_ecn_timer(unsigned int, std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >)  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::largest_send_mtu() const  -  -
0.03%  libc.so.6  [.] 0x00000000000625e1  -  -
0.03%  [kernel.kallsyms]  [k] validate_xmit_xfrm  -  -
0.03%  pace_external_peer  [.] pace::http::multiplex_fields::valid_path(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)  -  -
0.03%  pace_external_peer  [.] pace::quic::native::connection_state::schedule()  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::finish_write()  -  -
0.03%  [kernel.kallsyms]  [k] apparmor_socket_sock_rcv_skb  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::received_early_data() const  -  -
0.03%  [kernel.kallsyms]  [k] ___sys_recvmsg  -  -
0.03%  pace_external_peer  [.] pace::quic::native::engine::holds(pace::quic::native::socket_binding const&) const  -  -
0.03%  pace_external_peer  [.] std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >::_M_erase(__gnu_cxx::__normal_iterator<pace::http::header_field*, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >, __gnu_cxx::__normal_iterator<pace::http::header_field*, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >) [clone .isra.0]  -  -
0.03%  pace_external_peer  [.] pace::cancellation_registration::cancellation_registration(pace::cancellation_token const&, pace::unique_function<void ()>)  -  -
0.03%  libc.so.6  [.] epoll_ctl  -  -
0.03%  pace_external_peer  [.] pace::http3::qpack::blocked_count() const  -  -
0.03%  libc.so.6  [.] 0x00000000000a14ac  -  -
0.03%  [kernel.kallsyms]  [k] ep_item_poll.isra.0  -  -
0.03%  libc.so.6  [.] 0x000000000009ee00  -  -
0.03%  libc.so.6  [.] 0x00000000001273d9  -  -
0.03%  libc.so.6  [.] 0x00000000000a1632  -  -
0.03%  libc.so.6  [.] 0x000000000016b545  -  -
0.03%  libc.so.6  [.] strcpy@plt  -  -
0.03%  libc.so.6  [.] 0x000000000016e349  -  -
0.03%  libc.so.6  [.] 0x00000000000a16c7  -  -
0.03%  libc.so.6  [.] 0x00000000000a0feb  -  -
0.03%  [vdso]  [.] 0x0000000000000980  -  -
0.03%  libc.so.6  [.] 0x00000000000a1bc3  -  -
0.03%  libc.so.6  [.] 0x00000000000a03fd  -  -
0.03%  libc.so.6  [.] 0x000000000005a315  -  -
0.03%  libc.so.6  [.] 0x000000000009eb27  -  -
0.03%  pace_external_peer  [.] pace::quic::wire::vector(std::vector<unsigned char, std::allocator<unsigned char> >&, std::span<unsigned char const, 18446744073709551615ul>)  -  -
0.03%  libc.so.6  [.] 0x000000000016b59b  -  -
0.03%  libc.so.6  [.] 0x00000000000a124a  -  -
0.03%  [kernel.kallsyms]  [k] apparmor_socket_sendmsg  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::id() const  -  -
0.03%  [kernel.kallsyms]  [k] __x64_sys_sendmmsg  -  -
0.03%  [kernel.kallsyms]  [k] mutex_lock  -  -
0.03%  pace_external_peer  [.] bool pace::io_context::io_awaiter::await_suspend<pace::task<pace::udp::datagram>::promise_type>(std::__n4861::coroutine_handle<pace::task<pace::udp::datagram>::promise_type>)  -  -
0.03%  pace_external_peer  [.] pace::http::header_map::reserve(unsigned long)  -  -
0.03%  pace_external_peer  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)@plt  -  -
0.03%  [kernel.kallsyms]  [k] rcu_segcblist_accelerate  -  -
0.03%  libc.so.6  [.] 0x000000000009ec2c  -  -
0.03%  libc.so.6  [.] 0x000000000009ee54  -  -
0.03%  libc.so.6  [.] 0x0000000000062d57  -  -
0.03%  [vdso]  [.] 0x0000000000000937  -  -
0.03%  pace_external_peer  [.] pace::http3::wire::engine::open_request(long)  -  -
0.03%  pace_external_peer  [.] std::_Sp_counted_ptr_inplace<pace::quic::native::stream_buffer, std::allocator<void>, (__gnu_cxx::_Lock_policy)2>::_M_destroy()  -  -
0.03%  pace_external_peer  [.] pace::http3::qpack::acknowledge(unsigned long, unsigned long, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&)  -  -
0.03%  libc.so.6  [.] 0x000000000016b695  -  -
0.03%  libc.so.6  [.] pthread_mutex_unlock  -  -
0.03%  pace_external_peer  [.] OSSL_PARAM_locate  -  -
0.03%  libc.so.6  [.] 0x00000000000a1074  -  -
0.03%  libc.so.6  [.] 0x000000000009ed30  -  -
0.03%  libc.so.6  [.] 0x000000000009ec6e  -  -
0.03%  libc.so.6  [.] 0x000000000008f3c0  -  -
0.03%  libc.so.6  [.] 0x000000000016e171  -  -
0.03%  [kernel.kallsyms]  [k] clear_highpages_kasan_tagged  -  -
0.03%  libc.so.6  [.] 0x000000000009ede5  -  -
0.03%  libc.so.6  [.] 0x00000000000a0342  -  -
0.03%  libc.so.6  [.] 0x00000000000a01a8  -  -
0.03%  [kernel.kallsyms]  [k] enqueue_task_fair  -  -
0.03%  pace_external_peer  [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::operator=(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&) [clone .isra.0]  -  -
0.03%  pace_external_peer  [.] pace::quic::native::stream::pending_write_bytes() const  -  -
0.03%  [kernel.kallsyms]  [k] memcmp  -  -
0.03%  libc.so.6  [.] 0x00000000001273fe  -  -
0.03%  [kernel.kallsyms]  [k] ip_skb_dst_mtu  -  -
0.03%  libc.so.6  [.] 0x000000000016b083  -  -
0.03%  [kernel.kallsyms]  [k] napi_consume_skb  -  -
0.03%  libc.so.6  [.] 0x000000000016b0a0  -  -
0.03%  pace_external_peer  [.] void pace::unique_function<void ()>::destroy_target<pace::io_context::on_cancel(pace::cancellation_token, pace::unique_function<void (std::error_code)>)::{lambda()#1}>(pace::unique_function<void ()>::storage&)  -  -
0.03%  pace_external_peer  [.] pace::cancellation_source::cancellation_source(pace::deadline)  -  -
0.03%  libc.so.6  [.] 0x00000000000a03fb  -  -
0.03%  libc.so.6  [.] 0x00000000000a03a0  -  -
0.03%  [kernel.kallsyms]  [k] __pcs_replace_full_main  -  -
0.03%  [kernel.kallsyms]  [k] task_tick_fair  -  -
0.03%  libc.so.6  [.] 0x000000000009eda7  -  -
0.03%  libc.so.6  [.] 0x000000000016b52f  -  -
0.03%  libc.so.6  [.] 0x000000000016ab14  -  -
0.03%  libc.so.6  [.] 0x00000000000a16bd  -  -
0.03%  libc.so.6  [.] strlen@plt  -  -
0.03%  libc.so.6  [.] 0x00000000000a01ac  -  -
0.03%  libc.so.6  [.] 0x000000000016b6d5  -  -
0.03%  libc.so.6  [.] 0x00000000000a0353  -  -
0.03%  libc.so.6  [.] 0x000000000009eaf0  -  -
0.03%  libc.so.6  [.] 0x00000000000a1590  -  -
0.03%  libc.so.6  [.] 0x000000000008f3ce  -  -
0.03%  pace_external_peer  [.] pace::io_context::timer_handle::~timer_handle()  -  -
0.03%  libc.so.6  [.] 0x00000000000a1233  -  -
0.03%  libc.so.6  [.] 0x00000000000a11e2  -  -
0.03%  [kernel.kallsyms]  [k] __srcu_read_unlock  -  -
0.03%  pace_external_peer  [.] pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type, pace::quic::engine_access::factory<pace::quic::default_policies, pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}>(pace::quic::engine_access::factory<pace::quic::default_policies>()::{lambda()#1}, std::conditional<is_same_v<pace::quic::default_policies::packet_io, pace::quic::io::injected>, std::optional<pace::quic::io::injected>, decltype(nullptr)>::type)::{lambda()#1})::{lambda()#1}::operator()() const::{lambda(void*)#6}::_FUN(void*)  -  -
0.03%  libc.so.6  [.] 0x00000000000a037d  -  -
0.03%  pace_external_peer  [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)  -  -
0.03%  libc.so.6  [.] 0x000000000009eaff  -  -
0.03%  [kernel.kallsyms]  [k] __list_del_entry_valid_or_report  -  -
0.03%  libc.so.6  [.] 0x000000000008f3ec  -  -
0.03%  [kernel.kallsyms]  [k] llist_reverse_order  -  -
0.03%  pace_external_peer  [.] std::__n4861::coroutine_handle<void> pace::task<pace::udp::datagram>::awaiter::await_suspend<pace::task<void>::promise_type>(std::__n4861::coroutine_handle<pace::task<void>::promise_type>)  -  -
0.03%  [kernel.kallsyms]  [k] import_ubuf  -  -
0.03%  pace_external_peer  [.] ossl_gcm_einit  -  -
0.03%  libc.so.6  [.] 0x000000000016df15  -  -
0.03%  libc.so.6  [.] 0x0000000000127432  -  -
0.03%  pace_external_peer  [.] void pace::quic::native::connection_state::handle<false>(pace::quic::wire::kind, pace::quic::wire::frame const&)  -  -
0.03%  libc.so.6  [.] 0x00000000000a1bd4  -  -
0.03%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::receive_packets<false>(std::weak_ptr<pace::quic::native::engine>, pace::quic::native::socket_binding)::{lambda(pace::quic::native::engine&, std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint const&, pace::udp::packet_info const&)#1}::operator()(pace::quic::native::engine&, std::span<std::byte const, 18446744073709551615ul>, pace::udp::endpoint const&, pace::udp::packet_info const&) const  -  -
0.03%  libc.so.6  [.] __sprintf_chk  -  -
0.03%  pace_external_peer  [.] ossl_lib_ctx_get_data  -  -
0.03%  libc.so.6  [.] 0x00000000000a15f1  -  -
0.03%  [vdso]  [.] 0x0000000000000948  -  -
0.03%  [kernel.kallsyms]  [k] __napi_poll  -  -
0.03%  libc.so.6  [.] 0x00000000000a01cc  -  -
0.03%  libc.so.6  [.] 0x00000000000a1944  -  -
0.03%  libc.so.6  [.] 0x00000000000a1b8d  -  -
0.03%  pace_external_peer  [.] OSSL_PARAM_set_octet_string  -  -
0.03%  [kernel.kallsyms]  [k] __css_rstat_updated  -  -
0.03%  libc.so.6  [.] 0x000000000009edfb  -  -
0.03%  pace_external_peer  [.] std::_Sp_counted_ptr_inplace<pace::cancellation_state, std::allocator<void>, (__gnu_cxx::_Lock_policy)2>::_M_dispose()  -  -
0.03%  [kernel.kallsyms]  [k] psi_group_change  -  -
0.03%  pace_external_peer  [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::operator=(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&) [clone .isra.0]  -  -
0.03%  [kernel.kallsyms]  [k] ep_autoremove_wake_function  -  -
0.03%  libc.so.6  [.] 0x000000000009eb0e  -  -
0.03%  libc.so.6  [.] 0x000000000012747d  -  -
0.03%  pace_external_peer  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)@plt  -  -
0.03%  libc.so.6  [.] 0x00000000000a15f6  -  -
0.03%  [vdso]  [.] 0x0000000000000922  -  -
0.03%  libc.so.6  [.] 0x000000000016b6de  -  -
0.03%  pace_external_peer  [.] OSSL_PARAM_set_uint64  -  -
0.03%  pace_external_peer  [.] pace::http3::(anonymous namespace)::check_combined_headers(pace::http::header_map const&, pace::http::header_map const&, pace::http3::limits) [clone .isra.0]  -  -
0.03%  libc.so.6  [.] 0x0000000000127404  -  -
0.03%  libc.so.6  [.] 0x000000000009eca0  -  -
0.03%  pace_external_peer  [.] pthread_rwlock_rdlock@plt  -  -
0.03%  [kernel.kallsyms]  [k] __skb_try_recv_from_queue  -  -
0.03%  [kernel.kallsyms]  [k] netdev_core_pick_tx  -  -
0.03%  [kernel.kallsyms]  [k] __raw_callee_save___kvm_vcpu_is_preempted  -  -
0.03%  libc.so.6  [.] 0x00000000001273f8  -  -
0.03%  libc.so.6  [.] 0x000000000016b6b0  -  -
0.03%  pace_external_peer  [.] pace::unique_function<void ()>& std::deque<pace::unique_function<void ()>, std::allocator<pace::unique_function<void ()> > >::emplace_back<pace::unique_function<void ()> >(pace::unique_function<void ()>&&) [clone .isra.0]  -  -
0.03%  [kernel.kallsyms]  [k] calc_global_load  -  -
0.03%  [kernel.kallsyms]  [k] __netif_rx  -  -
0.03%  [kernel.kallsyms]  [k] tomoyo_socket_sendmsg  -  -
0.03%  [kernel.kallsyms]  [k] scx_allow_ttwu_queue  -  -
0.03%  libc.so.6  [.] 0x00000000000a12db  -  -
0.03%  pace_external_peer  [.] pace::quic::native::(anonymous namespace)::handle(std::shared_ptr<pace::quic::native::connection_state> const&, std::shared_ptr<pace::quic::native::stream_buffer>)  -  -
0.03%  libc.so.6  [.] 0x00000000000a1593  -  -
0.02%  libc.so.6  [.] pthread_mutex_lock  -  -
0.02%  libc.so.6  [.] 0x00000000000a01a0  -  -
0.02%  libc.so.6  [.] 0x00000000000a12d1  -  -
0.02%  pace_external_peer  [.] pace::ascii::iequals(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)  -  -
0.02%  libc.so.6  [.] 0x00000000000a1441  -  -
0.02%  libc.so.6  [.] 0x00000000000a1693  -  -
0.02%  pace_external_peer  [.] pace::udp::(anonymous namespace)::check(pace::io_context&, int, bool)  -  -
0.02%  pace_external_peer  [.] pace::reactor_signal::awaiter::await_resume() const  -  -
0.02%  libc.so.6  [.] 0x000000000016b572  -  -
0.02%  libc.so.6  [.] 0x00000000000a01fc  -  -
0.02%  [kernel.kallsyms]  [k] sched_balance_trigger  -  -
0.02%  libc.so.6  [.] 0x000000000009ec5b  -  -
0.02%  libc.so.6  [.] 0x00000000000a137f  -  -
0.02%  [kernel.kallsyms]  [k] memcg_state_val_in_pages  -  -
0.02%  pace_external_peer  [.] gcm_gmult_avx  -  -
0.02%  pace_external_peer  [.] pace::http::compression::write_integer(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, unsigned long, unsigned int, unsigned int)  -  -
0.02%  libc.so.6  [.] 0x0000000000062607  -  -
0.02%  pace_external_peer  [.] std::_Rb_tree_iterator<std::pair<unsigned long const, pace::quic::native::sent_packet> > std::_Rb_tree<unsigned long, std::pair<unsigned long const, pace::quic::native::sent_packet>, std::_Select1st<std::pair<unsigned long const, pace::quic::native::sent_packet> >, std::less<unsigned long>, std::allocator<std::pair<unsigned long const, pace::quic::native::sent_packet> > >::_M_emplace_hint_unique<unsigned long const&, pace::quic::native::sent_packet>(std::_Rb_tree_const_iterator<std::pair<unsigned long const, pace::quic::native::sent_packet> >, unsigned long const&, pace::quic::native::sent_packet&&)  -  -
0.02%  libc.so.6  [.] 0x00000000000a12b6  -  -
0.02%  libc.so.6  [.] 0x000000000009ec62  -  -
0.02%  libc.so.6  [.] 0x00000000000a0224  -  -
0.02%  libc.so.6  [.] 0x00000000000a01a2  -  -
0.02%  libc.so.6  [.] 0x00000000000a127b  -  -
0.02%  libc.so.6  [.] 0x000000000016d9db  -  -
0.02%  libc.so.6  [.] 0x00000000000a0213  -  -
0.02%  [kernel.kallsyms]  [k] ep_done_scan  -  -
0.02%  libc.so.6  [.] 0x00000000000a1018  -  -
0.02%  libc.so.6  [.] 0x000000000009ec38  -  -
0.02%  pace_external_peer  [.] pace::quic::native::connection_state::finish_observation(pace::quic::native::path_view, unsigned long, bool)  -  -
0.02%  libc.so.6  [.] 0x000000000009edd0  -  -
0.02%  pace_external_peer  [.] pace::quic::wire::prefix(pace::quic::wire::kind, unsigned int, std::span<unsigned char const, 18446744073709551615ul>, std::span<unsigned char const, 18446744073709551615ul>, unsigned long)  -  -
0.02%  [kernel.kallsyms]  [k] netif_rx_internal  -  -
0.02%  libc.so.6  [.] 0x000000000012745e  -  -
0.02%  [vdso]  [.] 0x0000000000000957  -  -
0.02%  pace_external_peer  [.] pace::http3::wire::engine::peer_bidi_limit(unsigned long)  -  -
0.02%  libc.so.6  [.] 0x00000000000a0fed  -  -
0.02%  libc.so.6  [.] 0x0000000000063c70  -  -
0.02%  libc.so.6  [.] 0x0000000000063c73  -  -
0.02%  libc.so.6  [.] 0x00000000000a17c0  -  -
0.02%  pace_external_peer  [.] ossl_drbg_get_ctx_params_no_lock  -  -
0.02%  libc.so.6  [.] 0x00000000000a1055  -  -
0.02%  libc.so.6  [.] 0x00000000000a12cb  -  -
0.02%  libc.so.6  [.] 0x00000000000a1697  -  -
0.02%  libc.so.6  [.] 0x00000000000a135a  -  -


#
# (Tip: To analyze cache line scalability issues use perf c2c record ... ; perf c2c report)
#
