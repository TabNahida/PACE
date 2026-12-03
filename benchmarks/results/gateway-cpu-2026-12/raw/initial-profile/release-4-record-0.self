# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 7K of event 'cycles'
# Event count (approx.): 17568288083
#
# Overhead  Command          Shared Object        Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ...................  ..............................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     5.18%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSRETQ_unsafe_stack
     2.23%  pace_http_gatew  libc.so.6            [.] malloc
     2.00%  pace_http_gatew  [kernel.kallsyms]    [k] rep_movs_alternative
     1.94%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64
     1.89%  pace_http_gatew  [kernel.kallsyms]    [k] syscall_return_via_sysret
     1.47%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack
     1.43%  pace_http_gatew  libc.so.6            [.] cfree
     1.35%  pace_http_gatew  [kernel.kallsyms]    [k] fdget
     1.32%  pace_http_gatew  pace_http_gateway    [.] pace::http::detail::invoke_handler(pace::http::detail::invoke_handler<pace::http::reverse_proxy>(std::shared_ptr<pace::http::reverse_proxy>, pace::http::request)::_ZN4pace4http6detail14invoke_handlerINS0_13reverse_proxyEEENS_4taskINS0_8responseEEESt10shared_ptrIT_ENS0_7requestE.Frame*) [clone .actor]
     1.15%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_framing(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&, std::basic_string_view<char, std::char_traits<char> >, bool)
     1.12%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::read_some(pace::tcp::stream::read_some(std::span<char, 18446744073709551615ul>)::_ZN4pace3tcp6stream9read_someESt4spanIcLm18446744073709551615EE.Frame*) [clone .actor]
     1.10%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irqsave
     1.04%  pace_http_gatew  [kernel.kallsyms]    [k] __raw_callee_save___pv_queued_spin_unlock
     0.88%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_transmit_skb
     0.88%  pace_http_gatew  [kernel.kallsyms]    [k] skb_release_data
     0.87%  pace_http_gatew  [kernel.kallsyms]    [k] skb_defer_free_flush
     0.85%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_head(pace::http::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool*)::_ZN4pace4http12_GLOBAL__N_19read_headINS_3tcp6streamEEENS_4taskISt8optionalINSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEEEERT_RSC_NS0_6limitsEPb.Frame*) [clone .actor]
     0.85%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg_locked
     0.82%  pace_http_gatew  [vdso]               [.] 0x000000000000092e
     0.78%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::serve(pace::http::reverse_proxy::implementation::serve(std::shared_ptr<pace::http::reverse_proxy::implementation>, pace::http::request)::_ZN4pace4http13reverse_proxy14implementation5serveESt10shared_ptrIS2_ENS0_7requestE.Frame*) [clone .actor]
     0.70%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_response(pace::http::(anonymous namespace)::read_response<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, std::basic_string_view<char, std::char_traits<char> >)::_ZN4pace4http12_GLOBAL__N_113read_responseINS_3tcp6streamEEENS_4taskINS0_8responseEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsESt17basic_string_viewIcSD_E.Frame*) [clone .actor]
     0.70%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_noprof
     0.69%  pace_http_gatew  [kernel.kallsyms]    [k] clear_highpages_kasan_tagged
     0.69%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::encode_response(pace::http::response const&, bool, bool, bool, std::optional<unsigned long>) [clone .isra.0]
     0.67%  pace_http_gatew  pace_http_gateway    [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_release()
     0.67%  pace_http_gatew  pace_http_gateway    [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::http::make_handler<pace::http::reverse_proxy>(pace::http::reverse_proxy&&)::{lambda(pace::http::request)#1}>::_M_invoke(std::_Any_data const&, pace::http::request&&)
     0.65%  pace_http_gatew  [kernel.kallsyms]    [k] do_epoll_ctl_file
     0.63%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.63%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::operator()(pace::http::request) const
     0.61%  pace_http_gatew  pace_http_gateway    [.] pace::detail::cancellation_registration::~cancellation_registration()
     0.60%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::run()
     0.60%  pace_http_gatew  [kernel.kallsyms]    [k] memset_orig
     0.60%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_fields(std::basic_string_view<char, std::char_traits<char> >, unsigned long)
     0.58%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_request_head(pace::http::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool&)::_ZN4pace4http12_GLOBAL__N_117read_request_headINS_3tcp6streamEEENS_4taskISt8optionalINS1_14parsed_requestEEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsERb.Frame*) [clone .actor]
     0.57%  pace_http_gatew  [kernel.kallsyms]    [k] __netif_receive_skb_core.constprop.0
     0.56%  pace_http_gatew  [kernel.kallsyms]    [k] fput
     0.54%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::write_all(pace::tcp::stream::write_all(std::basic_string_view<char, std::char_traits<char> >)::_ZN4pace3tcp6stream9write_allESt17basic_string_viewIcSt11char_traitsIcEE.Frame*) [clone .actor]
     0.51%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output2
     0.50%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::encode_request(pace::http::request const&)
     0.49%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::process_connection(pace::http::(anonymous namespace)::process_connection<pace::tcp::stream, std::function<pace::task<pace::http::response> (pace::http::request)> >(pace::tcp::stream&, std::function<pace::task<pace::http::response> (pace::http::request)> const&, pace::http::server_options const&)::_ZN4pace4http12_GLOBAL__N_118process_connectionINS_3tcp6streamESt8functionIFNS_4taskINS0_8responseEEENS0_7requestEEEEENS6_IvEERT_RKT0_RKNS0_14server_optionsE.Frame*) [clone .actor]
     0.49%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_established
     0.49%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::on_cancel(pace::cancellation_token, std::function<void (std::error_code)>)
     0.48%  pace_http_gatew  [kernel.kallsyms]    [k] __inet_lookup_established
     0.47%  pace_http_gatew  [kernel.kallsyms]    [k] aa_inet_msg_perm
     0.47%  pace_http_gatew  [vdso]               [.] __vdso_clock_gettime
     0.47%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::error() const
     0.47%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::equal_ci(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)
     0.47%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_field(std::basic_string_view<char, std::char_traits<char> >)
     0.46%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::cancellation_handle::cancel()
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_poll
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] sock_poll
     0.45%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::exchange(pace::http::reverse_proxy::implementation::exchange(pace::http::reverse_proxy::implementation::worker_state&, unsigned long, pace::http::request)::_ZN4pace4http13reverse_proxy14implementation8exchangeERNS2_12worker_stateEmNS0_7requestE.Frame*) [clone .actor]
     0.43%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::tokens(std::basic_string_view<char, std::char_traits<char> >)
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] __virt_addr_valid
     0.42%  pace_http_gatew  [kernel.kallsyms]    [k] pvclock_clocksource_read_nowd
     0.42%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::write_response(pace::http::(anonymous namespace)::write_response<pace::tcp::stream>(pace::tcp::stream&, std::variant<pace::http::response, pace::http::streaming_response>&, bool&, bool, bool, pace::http::server_options const&)::_ZN4pace4http12_GLOBAL__N_114write_responseINS_3tcp6streamEEENS_4taskIbEERT_RSt7variantIJNS0_8responseENS0_18streaming_responseEEERbbbRKNS0_14server_optionsE.Frame*) [clone .actor]
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] __dev_queue_xmit
     0.41%  pace_http_gatew  pace_http_gateway    [.] pace::http::router::operator()(pace::http::request) const
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_post_alloc_hook
     0.41%  pace_http_gatew  pace_http_gateway    [.] pace::detail::cancellation_registration::cancellation_registration(pace::cancellation_token const&, std::function<void ()>)
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] mod_memcg_state
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_write_xmit
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] ep_poll_callback
     0.40%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::valid_token(std::basic_string_view<char, std::char_traits<char> >)
     0.38%  pace_http_gatew  [kernel.kallsyms]    [k] net_rx_action
     0.38%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_recvmsg_locked
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_node_noprof
     0.37%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::strip_headers(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >&, bool)
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] native_write_msr
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_safe_stack
     0.36%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::request(pace::http::request&&)
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_new_data_sent
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] __pv_queued_spin_lock_slowpath
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] __skb_datagram_iter
     0.34%  pace_http_gatew  pace_http_gateway    [.] pace::http::basic_client<pace::tcp::stream>::send(pace::http::basic_client<pace::tcp::stream>::send(pace::http::request)::_ZN4pace4http12basic_clientINS_3tcp6streamEE4sendENS0_7requestE.Frame*) [clone .actor]
     0.33%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace(unsigned long, unsigned long, char const*, unsigned long)
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] __ip_queue_xmit
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_sendto
     0.31%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::strip_headers(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >&, bool)::{lambda(pace::http::header_field const&)#1}::operator()(pace::http::header_field const&) const
     0.31%  pace_http_gatew  pace_http_gateway    [.] std::enable_if<is_constructible_v<pace::http::response, pace::http::response>, pace::http::response&>::type std::optional<pace::http::response>::emplace<pace::http::response>(pace::http::response&&) [clone .isra.0]
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_acked
     0.30%  pace_http_gatew  libc.so.6            [.] 0x000000000009ebfb
     0.30%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::~request()
     0.30%  pace_http_gatew  libc.so.6            [.] pthread_mutex_lock
     0.29%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*)
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] do_softirq.part.0
     0.29%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_move_assign(std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>&&)
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] _find_first_bit
     0.29%  pace_http_gatew  pace_http_gateway    [.] std::__n4861::coroutine_handle<void> pace::task<pace::http::response>::awaiter::await_suspend<pace::task<pace::http::response>::promise_type>(std::__n4861::coroutine_handle<pace::task<pace::http::response>::promise_type>)
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::timer_handle::~timer_handle()
     0.28%  pace_http_gatew  pace_http_gateway    [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::__shared_count(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&)
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] do_syscall_64
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irq
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] fpregs_assert_state_consistent
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_space_adjust
     0.26%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::awaiter::await_resume()
     0.26%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*, unsigned long)
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] kvm_clock_get_cycles
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] sock_rfree
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] sk_filter_trim_cap
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack_update_rtt
     0.25%  pace_http_gatew  libc.so.6            [.] __send
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ep_remove
     0.25%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_reset() [clone .part.0]
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_free_hook
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ep_send_events
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] handle_softirqs
     0.25%  pace_http_gatew  pace_http_gateway    [.] pace::detail::scoped_operation(pace::detail::scoped_operation<pace::with_options<pace::http::response>(pace::task<pace::http::response>, pace::operation_options)::{lambda()#1}>(pace::with_options<pace::http::response>(pace::task<pace::http::response>, pace::operation_options)::{lambda()#1}, pace::operation_options)::_ZN4pace6detail16scoped_operationIZNS_12with_optionsINS_4http8responseEEEDaNS_4taskIT_EENS_17operation_optionsEEUlvE_EENS5_INS0_12entry_resultIDTcl12invoke_entrycl7declvalIRS6_EEclL_ZSt7declvalIRNS_10io_contextEEDTcl9__declvalIS6_ELi0EEEvEEEEE4typeEEES6_S8_.Frame*) [clone .actor]
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] try_charge_memcg
     0.25%  pace_http_gatew  pace_http_gateway    [.] std::enable_if<((__exactly_once<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type>)&&(is_constructible_v<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type, pace::http::response>))&&(is_assignable_v<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type&, pace::http::response>), std::variant<pace::http::response, pace::http::streaming_response>&>::type std::variant<pace::http::response, pace::http::streaming_response>::operator=<pace::http::response>(pace::http::response&&) [clone .isra.0]
     0.24%  pace_http_gatew  pace_http_gateway    [.] pace::task<std::optional<pace::http::(anonymous namespace)::parsed_request> >::awaiter::await_resume()
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __check_object_size
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_v4_rcv
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000008f38e
     0.23%  pace_http_gatew  libc.so.6            [.] epoll_ctl
     0.23%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __account_obj_stock
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] try_to_wake_up
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] _find_next_bit
     0.23%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator new(unsigned long)
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_free
     0.22%  pace_http_gatew  libc.so.6            [.] 0x00000000000974ac
     0.22%  pace_http_gatew  libc.so.6            [.] 0x000000000009eb09
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] sock_def_readable
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_finish_core
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] raw_local_deliver
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] __alloc_skb
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_unlock
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_lock
     0.21%  pace_http_gatew  libc.so.6            [.] 0x000000000009a72e
     0.21%  pace_http_gatew  pace_http_gateway    [.] memcpy@plt
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rearm_rto
     0.20%  pace_http_gatew  libc.so.6            [.] clock_gettime
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ip_output
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] mutex_lock
     0.19%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::validate_output_field(pace::http::header_field const&)
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __copy_skb_header
     0.19%  pace_http_gatew  pace_http_gateway    [.] std::__n4861::coroutine_handle<void> pace::task<std::optional<pace::http::(anonymous namespace)::parsed_request> >::awaiter::await_suspend<pace::task<void>::promise_type>(std::__n4861::coroutine_handle<pace::task<void>::promise_type>)
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __mod_timer
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_after_hwframe
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] _copy_from_user
     0.19%  pace_http_gatew  libc.so.6            [.] 0x00000000000a03c2
     0.19%  pace_http_gatew  pace_http_gateway    [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::http::router>::_M_invoke(std::_Any_data const&, pace::http::request&&)
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __wake_up_common
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] enqueue_to_backlog
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] lock_sock_nested
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] skb_clone_tx_timestamp
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __list_del_entry_valid_or_report
     0.19%  pace_http_gatew  libc.so.6            [.] 0x000000000016e35d
     0.19%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::trailer_declaration(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] skb_attempt_defer_free
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_cwnd_event_tx_start
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] process_backlog
     0.18%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] loopback_xmit
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] ep_item_poll.isra.0
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] ttwu_queue_wakelist
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] dev_hard_start_xmit
     0.16%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::operator=(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&&) [clone .isra.0]
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_recvfrom
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] ktime_get
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __list_add_valid_or_report
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] skb_page_frag_refill
     0.16%  pace_http_gatew  libc.so.6            [.] 0x000000000016b6c3
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_unlock_irqrestore
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] dst_release
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __x86_indirect_thunk_rax
     0.16%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::chrono::_V2::steady_clock::now()
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_wfree
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_select_window
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __local_bh_enable_ip
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response()
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_data_queue
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::call_at(std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, std::function<void ()>)
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] sk_free
     0.15%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::exchange(pace::http::reverse_proxy::implementation::worker_state&, unsigned long, pace::http::request)
     0.15%  pace_http_gatew  pace_http_gateway    [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::operator=(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&) [clone .isra.0]
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] hook_socket_sendmsg
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_schedule_loss_probe
     0.15%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::~response()
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] eth_type_trans
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] kmalloc_reserve
     0.15%  pace_http_gatew  libc.so.6            [.] 0x000000000016b500
     0.15%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::find_local_state(void const*)


#
# (Tip: Search options using a keyword: perf report -h <keyword>)
#
